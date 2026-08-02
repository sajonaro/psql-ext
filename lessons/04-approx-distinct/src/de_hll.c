/*
 * Lesson 04 -- bounded-memory aggregate state, and real parallel aggregation.
 *
 * de_approx_distinct(anyelement) -> bigint
 *
 * Data engineering problem: COUNT(DISTINCT user_id) over a large table either
 * sorts the whole column or builds a hash table proportional to the number of
 * distinct values. On a billion-row event table that is the expensive part of
 * the query, and you usually only need the number to two significant figures.
 *
 * HyperLogLog answers it in a fixed 4 KB, whatever the cardinality.
 *
 * The idea in one paragraph: hash every value. Use the first `p` bits of the
 * hash to pick one of 2^p registers. Count the leading zeros in the remaining
 * bits -- a hash with k leading zeros turns up roughly once every 2^k distinct
 * values, so the largest k seen in a register is evidence about how many
 * distinct values landed there. Averaging that evidence across all registers
 * (harmonically, which suppresses outliers) estimates the total.
 *
 * Two things make this lesson different from Lesson 03:
 *   1. The state is a fixed-size struct. Cardinality does not change its size.
 *   2. It implements SERIALFUNC/DESERIALFUNC, which is what finally unlocks
 *      parallel aggregation for an `internal` transition type.
 */
#include "postgres.h"
#include "fmgr.h"

#include <math.h>

#include "access/hash.h"        /* hash_any() */
#include "catalog/pg_type.h"
#include "nodes/execnodes.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/typcache.h"     /* lookup_type_cache() */
#include "varatt.h"             /* PG16+: SET_VARSIZE, VARDATA, VARSIZE_ANY_EXHDR */

PG_MODULE_MAGIC;

/*
 * Precision is a compile-time constant, deliberately. Making it a runtime
 * parameter means every state carries its precision, combine has to reject
 * mismatches, and the serialized format needs a header -- all worth doing in a
 * production extension, all noise in a lesson. See the exercises.
 *
 *   p  = 12  ->  m = 4096 registers  ->  4 KB state  ->  ~1.04/sqrt(m) = 1.6% error
 */
#define HLL_PRECISION   12
#define HLL_REGISTERS   (1 << HLL_PRECISION)

typedef struct HllState
{
    uint8   registers[HLL_REGISTERS];
} HllState;

/* alpha_m, the bias correction constant from the HyperLogLog paper. */
static double
hll_alpha(int m)
{
    switch (m)
    {
        case 16: return 0.673;
        case 32: return 0.697;
        case 64: return 0.709;
        default: return 0.7213 / (1.0 + 1.079 / (double) m);
    }
}

static HllState *
hll_state_new(FunctionCallInfo fcinfo)
{
    MemoryContext aggcontext;
    MemoryContext oldcontext;
    HllState     *st;

    if (!AggCheckCallContext(fcinfo, &aggcontext))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("de_hll support function called in non-aggregate context")));

    oldcontext = MemoryContextSwitchTo(aggcontext);
    /* palloc0 matters: an unset register must read as 0, meaning "never hit". */
    st = (HllState *) palloc0(sizeof(HllState));
    MemoryContextSwitchTo(oldcontext);

    return st;
}

PG_FUNCTION_INFO_V1(de_hll_trans);

Datum
de_hll_trans(PG_FUNCTION_ARGS)
{
    HllState   *st;
    Oid         valtype;
    TypeCacheEntry *typentry;
    uint32      hash;
    uint32      index;
    uint32      remainder;
    uint8       rho;

    st = PG_ARGISNULL(0) ? hll_state_new(fcinfo)
                         : (HllState *) PG_GETARG_POINTER(0);

    /* A NULL is not a value. Skip it without disturbing the registers. */
    if (PG_ARGISNULL(1))
        PG_RETURN_POINTER(st);

    valtype = get_fn_expr_argtype(fcinfo->flinfo, 1);
    if (!OidIsValid(valtype))
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("could not determine input data type")));

    /*
     * Every hashable type in PostgreSQL registers a hash function -- it is the
     * same one hash joins and hash aggregates use. Looking it up through the
     * type cache means we hash int4 as an integer and text as text, honoring
     * each type's own notion of equality. (Rolling our own hash over the
     * type's text output would work too, but would make 1 and 1.0 distinct for
     * numeric, which is not what the type says.)
     */
    typentry = lookup_type_cache(valtype, TYPECACHE_HASH_PROC_FINFO);
    if (!OidIsValid(typentry->hash_proc_finfo.fn_oid))
        ereport(ERROR,
                (errcode(ERRCODE_UNDEFINED_FUNCTION),
                 errmsg("could not identify a hash function for type %s",
                        format_type_be(valtype))));

    /*
     * PG_GET_COLLATION(), not typentry->typcollation.
     *
     * The type cache knows the type's DEFAULT collation. The collation that
     * actually governs THIS call comes from the expression -- a column declared
     * `text COLLATE ci`, or an explicit COLLATE in the query -- and the executor
     * hands it to us in fcinfo. Under a case-insensitive, non-deterministic
     * collation 'abc' and 'ABC' ARE the same value, and hashtext honors that
     * only if you pass the right collation through.
     *
     * Using the type default instead made this aggregate disagree with SQL's own
     * DISTINCT: count(DISTINCT v) said 2 while de_approx_distinct(v) said 3.
     */
    hash = DatumGetUInt32(FunctionCall1Coll(&typentry->hash_proc_finfo,
                                            PG_GET_COLLATION(),
                                            PG_GETARG_DATUM(1)));

    /*
     * Top HLL_PRECISION bits select the register; the rest supply the run of
     * leading zeros. Splitting the same hash two ways is safe because the bits
     * are independent.
     */
    index = hash >> (32 - HLL_PRECISION);
    remainder = hash << HLL_PRECISION;

    /*
     * rho = position of the leftmost 1-bit in the remainder, counting from 1.
     * If the remainder is all zeros, every one of the (32 - p) usable bits was
     * zero, so rho saturates at that many plus one.
     */
    if (remainder == 0)
        rho = (uint8) (32 - HLL_PRECISION + 1);
    else
    {
        rho = 1;
        while ((remainder & 0x80000000u) == 0)
        {
            rho++;
            remainder <<= 1;
        }
    }

    /*
     * Keep the maximum. This is what makes the state a semilattice: applying a
     * value twice changes nothing, and merging two states is a pointwise max.
     * That property is exactly why COMBINEFUNC can be trivially correct.
     */
    if (rho > st->registers[index])
        st->registers[index] = rho;

    PG_RETURN_POINTER(st);
}

PG_FUNCTION_INFO_V1(de_hll_final);

Datum
de_hll_final(PG_FUNCTION_ARGS)
{
    HllState *st;
    double    sum = 0.0;
    int       zeros = 0;
    double    m = (double) HLL_REGISTERS;
    double    estimate;
    int       i;

    if (PG_ARGISNULL(0))
        PG_RETURN_INT64(0);     /* no rows at all */

    st = (HllState *) PG_GETARG_POINTER(0);

    for (i = 0; i < HLL_REGISTERS; i++)
    {
        sum += 1.0 / (double) (1ULL << st->registers[i]);
        if (st->registers[i] == 0)
            zeros++;
    }

    /* The raw harmonic-mean estimator. */
    estimate = hll_alpha(HLL_REGISTERS) * m * m / sum;

    /*
     * Small-range correction. Below roughly 2.5*m the raw estimator is badly
     * biased, but empty registers carry exact information: if V registers are
     * still zero, linear counting gives m*ln(m/V), which is near exact.
     * Without this branch, counting 100 distinct values returns something like
     * 130 -- and the small-cardinality tests exist to catch its absence.
     */
    if (estimate <= 2.5 * m && zeros > 0)
        estimate = m * log(m / (double) zeros);

    /*
     * Large-range correction, for when the 32-bit hash space starts to collide.
     */
    else if (estimate > (1.0 / 30.0) * 4294967296.0)
        estimate = -4294967296.0 * log(1.0 - estimate / 4294967296.0);

    PG_RETURN_INT64((int64) (estimate + 0.5));
}

PG_FUNCTION_INFO_V1(de_hll_combine);

Datum
de_hll_combine(PG_FUNCTION_ARGS)
{
    HllState *s1;
    HllState *s2;
    int       i;

    if (PG_ARGISNULL(0) && PG_ARGISNULL(1))
        PG_RETURN_NULL();
    if (PG_ARGISNULL(0))
        PG_RETURN_POINTER((HllState *) PG_GETARG_POINTER(1));
    if (PG_ARGISNULL(1))
        PG_RETURN_POINTER((HllState *) PG_GETARG_POINTER(0));

    s1 = (HllState *) PG_GETARG_POINTER(0);
    s2 = (HllState *) PG_GETARG_POINTER(1);

    /*
     * Merging is a pointwise maximum, and that is the entire proof that this
     * aggregate parallelizes correctly: max is associative and commutative, so
     * the answer does not depend on how the rows were split across workers or
     * the order the partials came back in.
     */
    for (i = 0; i < HLL_REGISTERS; i++)
        if (s2->registers[i] > s1->registers[i])
            s1->registers[i] = s2->registers[i];

    PG_RETURN_POINTER(s1);
}

/* ---------------------------------------------------------------------------
 * Serialization: the piece Lesson 03 was missing.
 *
 * A parallel worker is a separate OS process. An `internal` state is a pointer
 * into that process's private memory and is meaningless to the leader. So the
 * planner will not use a parallel aggregate for an internal-state aggregate at
 * all -- unless you supply these two functions, which convert the state to and
 * from a bytea that can travel through shared memory.
 *
 * Our state is a flat array of bytes, so this is a memcpy. A state containing
 * pointers would need a real encoding.
 * ------------------------------------------------------------------------ */

PG_FUNCTION_INFO_V1(de_hll_serial);

Datum
de_hll_serial(PG_FUNCTION_ARGS)
{
    HllState *st;
    bytea    *result;

    if (PG_ARGISNULL(0))
        PG_RETURN_NULL();

    st = (HllState *) PG_GETARG_POINTER(0);

    result = (bytea *) palloc(VARHDRSZ + sizeof(HllState));
    SET_VARSIZE(result, VARHDRSZ + sizeof(HllState));
    memcpy(VARDATA(result), st, sizeof(HllState));

    PG_RETURN_BYTEA_P(result);
}

PG_FUNCTION_INFO_V1(de_hll_deserial);

Datum
de_hll_deserial(PG_FUNCTION_ARGS)
{
    bytea    *sstate;
    HllState *st;

    if (PG_ARGISNULL(0))
        PG_RETURN_NULL();

    sstate = PG_GETARG_BYTEA_PP(0);

    if (VARSIZE_ANY_EXHDR(sstate) != sizeof(HllState))
        ereport(ERROR,
                (errcode(ERRCODE_DATA_CORRUPTED),
                 errmsg("invalid serialized de_hll state")));

    /* hll_state_new puts this in the aggregate context, which is where the
     * deserialized state must live -- it outlives this function call. */
    st = hll_state_new(fcinfo);
    memcpy(st, VARDATA_ANY(sstate), sizeof(HllState));

    PG_RETURN_POINTER(st);
}
