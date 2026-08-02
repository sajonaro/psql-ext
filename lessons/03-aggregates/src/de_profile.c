/*
 * Lesson 03 -- user-defined aggregates.
 *
 * de_profile(anyelement) -> jsonb
 *
 * Data engineering problem: before you trust a column you want to know what is
 * in it -- how many rows, how many NULLs, how wide the values are, what a few of
 * them look like. Done in SQL that is four separate aggregates and four passes
 * of thinking. Done as one aggregate it is a single pass with one state.
 *
 * An aggregate in PostgreSQL is three C functions and a declaration:
 *
 *   SFUNC       (state, value) -> state     called once per input row
 *   FINALFUNC   (state)        -> result    called once, at the end
 *   COMBINEFUNC (state, state) -> state     merges two partial states
 *
 * The interesting part is not the arithmetic. It is knowing which memory context
 * the state must live in.
 */
#include "postgres.h"
#include "fmgr.h"

#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "mb/pg_wchar.h"        /* pg_mbstrlen() */
#include "nodes/execnodes.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"   /* jsonb_in() */
#include "utils/json.h"         /* escape_json() */
#include "utils/lsyscache.h"    /* getTypeOutputInfo() */
#include "utils/memutils.h"

PG_MODULE_MAGIC;

/* Keeping the sample small keeps the state small and the output readable. */
#define PROFILE_MAX_SAMPLES 5

typedef struct ProfileState
{
    int64   n;                                  /* rows seen, including NULLs */
    int64   nulls;
    int32   min_len;                            /* -1 until the first non-NULL */
    int32   max_len;
    int     nsamples;
    char   *samples[PROFILE_MAX_SAMPLES];       /* distinct, in encounter order */
} ProfileState;

/*
 * Allocate the state in the aggregate's own memory context.
 *
 * This is the mistake everyone makes once. When your transition function runs,
 * CurrentMemoryContext is the *per-tuple* context, which the executor resets
 * after every input row. State allocated there is freed out from under you
 * before the next call. The symptom is not a clean crash -- it is a state struct
 * full of plausible-looking garbage.
 *
 * AggCheckCallContext hands back the context that lives for the whole
 * aggregation, and returns 0 if we are not actually being called as an
 * aggregate -- which is what stops someone calling de_profile_trans() directly
 * from SQL and handing us a bogus pointer as `internal`.
 */
static ProfileState *
profile_state_new(FunctionCallInfo fcinfo)
{
    MemoryContext aggcontext;
    MemoryContext oldcontext;
    ProfileState *st;

    if (!AggCheckCallContext(fcinfo, &aggcontext))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("de_profile support function called in non-aggregate context")));

    oldcontext = MemoryContextSwitchTo(aggcontext);
    st = (ProfileState *) palloc0(sizeof(ProfileState));
    st->min_len = -1;
    st->max_len = -1;
    MemoryContextSwitchTo(oldcontext);

    return st;
}

/* Record a value's text form in the sample list if it is new and there is room. */
static void
profile_add_sample(ProfileState *st, const char *val, MemoryContext aggcontext)
{
    MemoryContext oldcontext;
    int           i;

    if (st->nsamples >= PROFILE_MAX_SAMPLES)
        return;

    /*
     * A linear scan is fine because the list is capped at five. Resist the urge
     * to reach for a hash table here: bounded state is the whole point, and
     * Lesson 04 shows what to do when the cardinality genuinely is unbounded.
     */
    for (i = 0; i < st->nsamples; i++)
        if (strcmp(st->samples[i], val) == 0)
            return;

    /* The copy must outlive this row, so it goes in the aggregate context. */
    oldcontext = MemoryContextSwitchTo(aggcontext);
    st->samples[st->nsamples++] = pstrdup(val);
    MemoryContextSwitchTo(oldcontext);
}

PG_FUNCTION_INFO_V1(de_profile_trans);

Datum
de_profile_trans(PG_FUNCTION_ARGS)
{
    ProfileState *st;
    MemoryContext aggcontext;

    /*
     * Check the return value, do not discard it. AggCheckCallContext only
     * assigns *aggcontext when it succeeds -- on failure the variable is left
     * uninitialized, and we pass it to profile_add_sample below. Ignoring the
     * result therefore turns "called from the wrong context" into a jump
     * through a garbage pointer instead of a clean error. SQL cannot reach
     * these functions today (you cannot produce a value of type `internal`),
     * so this is unreachable -- but core checks it everywhere, and unreachable
     * today is not the same as unreachable after the next edit.
     */
    if (!AggCheckCallContext(fcinfo, &aggcontext))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("de_profile_trans called in non-aggregate context")));

    /*
     * On the very first row the state argument is NULL, because the aggregate
     * declaration gave no INITCOND. Creating the state lazily like this is the
     * normal pattern for internal-typed state.
     */
    st = PG_ARGISNULL(0) ? profile_state_new(fcinfo)
                         : (ProfileState *) PG_GETARG_POINTER(0);

    st->n++;

    if (PG_ARGISNULL(1))
    {
        /* This branch is the reason the SQL declaration omits STRICT. */
        st->nulls++;
    }
    else
    {
        Oid     valtype;
        Oid     outfunc;
        bool    typisvarlena;
        char   *str;
        int32   len;

        /*
         * The aggregate is declared over `anyelement`, so the concrete input
         * type is only known at runtime. get_fn_expr_argtype reads it off the
         * parsed expression; getTypeOutputInfo then finds that type's output
         * function, the same one psql uses to print the value.
         *
         * Going through the output function is what makes this aggregate work
         * on int, text, timestamp, or a user-defined type without knowing
         * anything about them. The cost is one text conversion per row -- an
         * honest trade for a profiling tool, and not one you would make in an
         * aggregate on a hot path.
         */
        valtype = get_fn_expr_argtype(fcinfo->flinfo, 1);
        if (!OidIsValid(valtype))
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("could not determine input data type")));

        getTypeOutputInfo(valtype, &outfunc, &typisvarlena);
        str = OidOutputFunctionCall(outfunc, PG_GETARG_DATUM(1));

        /* Characters, not bytes: 'Café' is 4 characters and 5 bytes. */
        len = (int32) pg_mbstrlen(str);

        if (st->min_len < 0 || len < st->min_len)
            st->min_len = len;
        if (len > st->max_len)
            st->max_len = len;

        profile_add_sample(st, str, aggcontext);

        /*
         * `str` itself was palloc'd in the per-tuple context by
         * OidOutputFunctionCall. We leave it alone: the executor's reset
         * reclaims it, and pfree'ing it here would just be extra bookkeeping.
         */
    }

    PG_RETURN_POINTER(st);
}

PG_FUNCTION_INFO_V1(de_profile_final);

Datum
de_profile_final(PG_FUNCTION_ARGS)
{
    ProfileState  *st;
    StringInfoData buf;
    int            i;

    /*
     * A NULL state means zero input rows. Returning a well-formed zero profile
     * is friendlier than returning NULL, and it means callers never have to
     * special-case the empty table.
     */
    st = PG_ARGISNULL(0) ? NULL : (ProfileState *) PG_GETARG_POINTER(0);

    initStringInfo(&buf);
    appendStringInfoChar(&buf, '{');

    if (st == NULL)
        appendStringInfoString(&buf,
            "\"n\":0,\"nulls\":0,\"min_len\":null,\"max_len\":null,\"samples\":[]");
    else
    {
        appendStringInfo(&buf, "\"n\":" INT64_FORMAT ",", st->n);
        appendStringInfo(&buf, "\"nulls\":" INT64_FORMAT ",", st->nulls);

        if (st->min_len < 0)
            appendStringInfoString(&buf, "\"min_len\":null,\"max_len\":null,");
        else
            appendStringInfo(&buf, "\"min_len\":%d,\"max_len\":%d,",
                             st->min_len, st->max_len);

        appendStringInfoString(&buf, "\"samples\":[");
        for (i = 0; i < st->nsamples; i++)
        {
            if (i > 0)
                appendStringInfoChar(&buf, ',');
            /*
             * escape_json is not optional. Sample values are arbitrary user
             * data; a value containing a quote or a backslash would otherwise
             * produce invalid JSON and an error from jsonb_in below.
             */
            escape_json(&buf, st->samples[i]);
        }
        appendStringInfoChar(&buf, ']');
    }

    appendStringInfoChar(&buf, '}');

    /*
     * Rather than construct a JsonbValue tree by hand, hand the text to jsonb's
     * own input function. DirectFunctionCall1 invokes a built-in by its C symbol
     * without a catalog lookup. This costs a parse; it buys code you can read.
     */
    PG_RETURN_DATUM(DirectFunctionCall1(jsonb_in, CStringGetDatum(buf.data)));
}

PG_FUNCTION_INFO_V1(de_profile_combine);

Datum
de_profile_combine(PG_FUNCTION_ARGS)
{
    ProfileState *s1;
    ProfileState *s2;
    MemoryContext aggcontext;
    int           i;

    /* Same reasoning as de_profile_trans: aggcontext is used below, so a
     * failed check must not fall through with it uninitialized. */
    if (!AggCheckCallContext(fcinfo, &aggcontext))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("de_profile_combine called in non-aggregate context")));

    /*
     * COMBINEFUNC merges two partial states into one. It is what partial
     * aggregation calls to fold the pieces back together, in both of the places
     * partial aggregation arises: parallel plans and partitionwise aggregation.
     *
     * It must be associative -- you do not control how the input was split or
     * the order the partials come back in. (Strictly, order-independence is what
     * is required; our sample list is "first five distinct in encounter order",
     * which does depend on order, so a merged profile can pick a different five
     * than a serial one would. Same count, same lengths, possibly different
     * samples. Acceptable for a profiling tool, worth knowing about.)
     *
     * Both arguments can be NULL: a partial that saw no rows contributes nothing.
     *
     * NOTE: nothing in this lesson can actually call this function. Declaring a
     * COMBINEFUNC is necessary but not sufficient -- a partial path also needs
     * the state to be serializable, which for STYPE = internal means a
     * SERIALFUNC. Lesson 04 adds one and this code finally runs. See README S9.
     */
    if (PG_ARGISNULL(0) && PG_ARGISNULL(1))
        PG_RETURN_NULL();
    if (PG_ARGISNULL(0))
        PG_RETURN_POINTER((ProfileState *) PG_GETARG_POINTER(1));
    if (PG_ARGISNULL(1))
        PG_RETURN_POINTER((ProfileState *) PG_GETARG_POINTER(0));

    s1 = (ProfileState *) PG_GETARG_POINTER(0);
    s2 = (ProfileState *) PG_GETARG_POINTER(1);

    s1->n += s2->n;
    s1->nulls += s2->nulls;

    if (s1->min_len < 0 || (s2->min_len >= 0 && s2->min_len < s1->min_len))
        s1->min_len = s2->min_len;
    if (s2->max_len > s1->max_len)
        s1->max_len = s2->max_len;

    for (i = 0; i < s2->nsamples; i++)
        profile_add_sample(s1, s2->samples[i], aggcontext);

    PG_RETURN_POINTER(s1);
}
