/*
 * Lesson 02 -- set-returning functions (SRFs).
 *
 * A scalar function is called once per row and returns once. An SRF is called
 * once per row of input and returns MANY rows. PostgreSQL offers two protocols
 * for that, and this file implements the same function in both so you can see
 * the trade-off rather than read about it.
 *
 *   value-per-call : the executor calls your function repeatedly; you hand back
 *                    one row each time and remember where you were. Rows stream
 *                    out; the caller can stop early; memory stays flat.
 *
 *   materialize    : you fill an entire tuplestore, then return once. Simpler
 *                    control flow, but every row exists before the first one is
 *                    consumed. Required when the executor asks for it (some
 *                    contexts do not allow value-per-call).
 *
 * Rule of thumb: value-per-call when the result can be large or the caller may
 * LIMIT; materialize when the result is small or the code is much clearer.
 */
#include "postgres.h"
#include "fmgr.h"

#include "funcapi.h"          /* FuncCallContext, SRF_ macros, InitMaterializedSRF */
#include "access/htup_details.h" /* heap_form_tuple */
#include "utils/builtins.h"
#include "lib/stringinfo.h"
/*
 * Required from PostgreSQL 16 onward: VARDATA_ANY / VARSIZE_ANY_EXHDR used to
 * arrive via postgres.h, but were split into their own header. Omitting it is
 * nastier than it looks -- gcc only warns and still links a .so in which the
 * result pointer is initialized from a truncated int.
 */
#include "varatt.h"

PG_MODULE_MAGIC;

/* The composite we return has two columns: (idx int, val text). */
#define DE_SPLIT_NCOLS 2

/*
 * State carried across value-per-call invocations. It must live in
 * multi_call_memory_ctx (see below), because the per-tuple context that is
 * current when your function runs is reset between calls.
 */
typedef struct SplitState
{
    int     nfields;
    char  **fields;    /* NUL-terminated copies, one per field */
} SplitState;

/*
 * Split `line` on `delim`, returning palloc'd NUL-terminated strings in the
 * CURRENT memory context. Semantics deliberately match string_to_array:
 * an empty input yields exactly one empty field, and empty fields between
 * consecutive delimiters are preserved -- position is meaningful in a data file.
 */
static SplitState *
split_text(text *line, text *delim)
{
    SplitState *st = (SplitState *) palloc(sizeof(SplitState));
    const char *s = VARDATA_ANY(line);
    int         slen = VARSIZE_ANY_EXHDR(line);
    const char *d = VARDATA_ANY(delim);
    int         dlen = VARSIZE_ANY_EXHDR(delim);
    int         capacity = 8;
    int         start = 0;
    int         i;

    if (dlen == 0)
        /*
         * ereport is how extensions raise SQL errors. It performs a non-local
         * exit (longjmp) back to the surrounding transaction, so nothing after
         * it in this function runs. Always give an errcode: clients and drivers
         * branch on it, and an unclassified error defaults to "internal error",
         * which wrongly suggests a server bug.
         */
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("delimiter must not be empty")));

    st->nfields = 0;
    st->fields = (char **) palloc(sizeof(char *) * capacity);

    for (i = 0; i <= slen - dlen; )
    {
        if (memcmp(s + i, d, dlen) == 0)
        {
            if (st->nfields == capacity)
            {
                capacity *= 2;
                st->fields = (char **) repalloc(st->fields, sizeof(char *) * capacity);
            }
            st->fields[st->nfields++] = pnstrdup(s + start, i - start);
            i += dlen;
            start = i;
        }
        else
            i++;
    }

    /* Whatever follows the last delimiter is the final field (possibly empty). */
    if (st->nfields == capacity)
    {
        capacity *= 2;
        st->fields = (char **) repalloc(st->fields, sizeof(char *) * capacity);
    }
    st->fields[st->nfields++] = pnstrdup(s + start, slen - start);

    return st;
}

/* Fill values[]/nulls[] for one output row. */
static void
fill_row(int idx, const char *val, Datum *values, bool *nulls)
{
    values[0] = Int32GetDatum(idx);
    values[1] = PointerGetDatum(cstring_to_text(val));
    nulls[0] = false;
    nulls[1] = false;
}

/* ---------------------------------------------------------------------------
 * Implementation 1: value-per-call
 * ------------------------------------------------------------------------ */

PG_FUNCTION_INFO_V1(de_split_line);

Datum
de_split_line(PG_FUNCTION_ARGS)
{
    FuncCallContext *funcctx;
    SplitState      *st;

    /*
     * SRF_IS_FIRSTCALL() is true exactly once per set. Everything that must
     * survive the whole scan is set up here.
     */
    if (SRF_IS_FIRSTCALL())
    {
        MemoryContext oldctx;
        TupleDesc     tupdesc;

        funcctx = SRF_FIRSTCALL_INIT();

        /*
         * THE critical line of this lesson. multi_call_memory_ctx lives as long
         * as the set does; the context that is current on entry is the per-tuple
         * context and gets reset before your next call. Allocate the state in
         * the wrong context and you get a use-after-free that usually shows up
         * as garbage data long before it shows up as a crash.
         */
        oldctx = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

        st = split_text(PG_GETARG_TEXT_PP(0), PG_GETARG_TEXT_PP(1));

        /*
         * The function was declared with OUT parameters, so the server knows
         * the row shape and hands it to us here. Asking at runtime -- instead of
         * hardcoding a descriptor -- is what lets one C function serve
         * polymorphic or redeclared signatures.
         */
        if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("function returning record called in context "
                            "that cannot accept type record")));

        /*
         * BlessTupleDesc assigns the anonymous descriptor a typmod so the rest
         * of the system can identify this row type. Skipping it produces
         * "record type has not been registered" at execution time.
         */
        funcctx->tuple_desc = BlessTupleDesc(tupdesc);
        funcctx->user_fctx = st;
        funcctx->max_calls = st->nfields;

        MemoryContextSwitchTo(oldctx);
    }

    /* Every call, including the first, lands here. */
    funcctx = SRF_PERCALL_SETUP();
    st = (SplitState *) funcctx->user_fctx;

    if (funcctx->call_cntr < funcctx->max_calls)
    {
        Datum     values[DE_SPLIT_NCOLS];
        bool      nulls[DE_SPLIT_NCOLS];
        HeapTuple tuple;

        fill_row((int) funcctx->call_cntr + 1,
                 st->fields[funcctx->call_cntr], values, nulls);

        /*
         * heap_form_tuple packs the Datums into the on-disk tuple layout the
         * executor expects. This allocation is in the per-tuple context, which
         * is correct: the tuple only has to survive until the caller consumes it.
         */
        tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);

        /* Hands back one row and tells the executor to call us again. */
        SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
    }

    /* Tears down multi_call_memory_ctx and ends the set. */
    SRF_RETURN_DONE(funcctx);
}

/* ---------------------------------------------------------------------------
 * Implementation 2: materialize mode
 * ------------------------------------------------------------------------ */

PG_FUNCTION_INFO_V1(de_split_line_mat);

Datum
de_split_line_mat(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    SplitState    *st;
    int            i;

    /*
     * InitMaterializedSRF (PostgreSQL 15+) does the bookkeeping that used to be
     * twenty lines of boilerplate: it checks that the caller allows materialize
     * mode, resolves the result TupleDesc, creates the tuplestore in the correct
     * (per-query) context and stores both back into rsinfo. Older extension code
     * you find in the wild does all of this by hand.
     */
    InitMaterializedSRF(fcinfo, 0);

    st = split_text(PG_GETARG_TEXT_PP(0), PG_GETARG_TEXT_PP(1));

    for (i = 0; i < st->nfields; i++)
    {
        Datum values[DE_SPLIT_NCOLS];
        bool  nulls[DE_SPLIT_NCOLS];

        fill_row(i + 1, st->fields[i], values, nulls);

        /*
         * Note the whole result set is built before we return. For a delimited
         * line that is fine. For a function that could yield ten million rows it
         * is not -- that is when you reach for value-per-call above.
         */
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    }

    /* Materialize mode returns no Datum; the rows are already in the store. */
    PG_RETURN_NULL();
}
