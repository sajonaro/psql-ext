# Lesson 03 — Aggregates

`de_profile(anyelement) → jsonb`: a one-pass column profile — row count, null
count, min/max value length, and a small sample of distinct values, returned as
one JSON document. It works on any type, and it reads every row exactly once.

The arithmetic is trivial. What this lesson is really about is **which memory
context the transition state lives in**, and why an aggregate whose state is
`internal` cannot be parallelized yet.

## 1. The problem

Before you trust a column you want to know what is actually in it. In plain SQL
that question is several aggregates stapled together:

```sql
SELECT count(*)                       AS n,
       count(*) - count(name)         AS nulls,
       min(length(name))              AS min_len,
       max(length(name))              AS max_len
FROM customers;
```

…and that still does not give you a *sample*, which is the part a human actually
reads. For samples you reach for a second query with `DISTINCT` and a `LIMIT`,
which is a second pass over the table.

`de_profile` answers the whole question in one pass, in one value:

```sql
SELECT de_profile(name ORDER BY name) FROM customers;
```
```
                                            profile
-----------------------------------------------------------------------------------------------
 {"n": 5, "nulls": 1, "max_len": 11, "min_len": 3, "samples": ["alice", "bob", "christopher"]}
```

Two details that make it useful rather than merely clever. `n` counts **rows**,
including NULL ones, so `n - nulls` is the non-null count and you never have to
remember which of `count(*)` and `count(col)` skips what. And `samples` holds
*distinct* values in encounter order, capped at five — `'alice'` appears twice in
the table and once in the sample.

The `ORDER BY` inside the aggregate call is not decoration. Without it the
encounter order is the scan order, and the sample list is whatever the executor
happened to hand you. That is fine in production and fatal in a regression test,
which is why every sampling assertion in `test/sql/de_profile.sql` sorts.

## 2. Run it

```bash
make lesson N=03
```

Expected: `All 1 tests passed.`

That compiles `src/de_profile.c` in the container, installs `de_profile.so` plus
the SQL script into the running server, then runs `test/sql/de_profile.sql`
through `pg_regress`, diffing the output byte-for-byte against
`test/expected/de_profile.out`.

## 3. The diagram

![Aggregate lifecycle](agg-lifecycle.svg)

## 4. The three functions

A PostgreSQL aggregate is not a special kind of function. It is a **catalog entry
that names ordinary functions** and describes what role each one plays:

| Role | Signature | Called |
|---|---|---|
| `SFUNC` (transition) | `(state, value) → state` | once per input row |
| `FINALFUNC` | `(state) → result` | once, after the last row |
| `COMBINEFUNC` | `(state, state) → state` | to merge two partial states |

`CREATE AGGREGATE` is pure wiring:

```sql
CREATE AGGREGATE de_profile(anyelement) (
    SFUNC       = de_profile_trans,
    STYPE       = internal,
    FINALFUNC   = de_profile_final,
    COMBINEFUNC = de_profile_combine,
    PARALLEL    = SAFE
);
```

`STYPE` is the type of the value carried between calls. It can be any SQL type —
plenty of aggregates use `bigint` or `numeric[]` — but here it is `internal`,
which means "an opaque C pointer" (section 5).

There is no `INITCOND`, so on the first row the executor passes **SQL NULL** as
the state. That is why `de_profile_trans` starts with:

```c
st = PG_ARGISNULL(0) ? profile_state_new(fcinfo)
                     : (ProfileState *) PG_GETARG_POINTER(0);
```

Lazy creation on the first call is the normal pattern for `internal` state; an
`INITCOND` is a *string literal* parsed by the state type's input function, and
there is no sensible string form of a C pointer.

The executor keeps one state per group. The `GROUP BY` case in the test is the
proof — two groups, two independent states, no leakage between them:

```sql
SELECT g, (de_profile(v ORDER BY v)->>'n')::bigint AS n
FROM (VALUES ('a','x'),('a','y'),('b','z')) t(g,v)
GROUP BY g ORDER BY g;
```
```
 g | n
---+---
 a | 2
 b | 1
```

## 5. `internal` state

`STYPE = internal` declares that the transition value is a raw pointer into
backend memory. SQL can never see it, store it, or print it — `internal` has no
input or output function, by design.

That has a direct consequence for safety. If a user could call

```sql
SELECT de_profile_final('4242'::internal);
```

they would be handing your C code an arbitrary pointer to dereference: a trivial
crash, and on a bad day worse. PostgreSQL blocks this in two layers. First, no
non-superuser can even produce an `internal` value, because nothing can construct
one. Second — and this is the layer your own code must supply —
**`AggCheckCallContext` returns 0 when the function is not being invoked as an
aggregate support function**:

```c
if (!AggCheckCallContext(fcinfo, &aggcontext))
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("de_profile support function called in non-aggregate context")));
```

Treat that check as mandatory in any function taking `internal`. It is the
difference between a clean error and a segfault in the postmaster's child.

The upside of `internal` is that the state is exactly the C struct you designed —
72 bytes here — with no serialization, no varlena header, no per-row copying. The
downside is section 9.

## 6. The memory context trap

**This is the section to read twice.** It is the single most common way a
first-time aggregate goes wrong, and its symptom is not a crash.

When your transition function is entered, `CurrentMemoryContext` is the
**per-tuple context** — the short-lived context the executor **resets after every
input row**. It exists precisely so that expression evaluation can allocate
freely without leaking across a scan of ten million rows.

So this, the obvious-looking code, is wrong:

```c
/* WRONG */
st = (ProfileState *) palloc0(sizeof(ProfileState));
```

The allocation succeeds. The first row is processed correctly. Then the executor
resets the context, the memory goes back on the free list, and on the next row
you are reading and writing a struct that something else now owns. What you get
back is not `ERROR`, and usually not a segfault — it is a profile full of
plausible-looking garbage: an `n` of 4 billion, a negative `min_len`, samples
that are fragments of unrelated strings. Whether it corrupts anything visible
depends on whether that memory has been handed out again yet, so it can pass a
five-row test and fail a five-million-row one.

The fix is `AggCheckCallContext`, which hands back the context that lives for the
**whole aggregation**:

```c
oldcontext = MemoryContextSwitchTo(aggcontext);
st = (ProfileState *) palloc0(sizeof(ProfileState));
st->min_len = -1;
st->max_len = -1;
MemoryContextSwitchTo(oldcontext);
```

The rule generalizes past the initial `palloc0`. **Anything the state points at
must live in the same context**, which is why `profile_add_sample` switches
contexts around its `pstrdup`:

```c
oldcontext = MemoryContextSwitchTo(aggcontext);
st->samples[st->nsamples++] = pstrdup(val);
MemoryContextSwitchTo(oldcontext);
```

A state struct allocated correctly but holding pointers into the per-tuple
context is exactly as broken, and harder to spot.

The mirror image is also worth naming: the string returned by
`OidOutputFunctionCall` is *supposed* to be in the per-tuple context, and
`de_profile_trans` deliberately leaves it there. It is needed only for the
duration of this row, and the executor's reset reclaims it for free. Calling
`pfree` on it would be correct and pointless. **Per-row scratch belongs in the
per-tuple context; anything that must survive the row belongs in the aggregate
context.** Getting that split right is most of the skill.

If you have read Lesson 02, this is the same lesson wearing different clothes:
there the long-lived context was `funcctx->multi_call_memory_ctx`, reached with
`SRF_FIRSTCALL_INIT`. Same trap, same failure mode, different accessor.

## 7. Why `STRICT` is wrong here

Marking a function `STRICT` tells PostgreSQL "if any argument is NULL, do not
call this — the answer is NULL." For a transition function that has a specific
and drastic meaning: **the executor skips the row entirely.**

That is exactly right for `sum()` or `avg()`, which want NULLs to vanish. It is
catastrophic here, because a strict `de_profile_trans` would never be told a NULL
row existed — and `nulls` is the single most useful number in a data profile.
It would also make `n` count only non-null rows, quietly turning a row count into
`count(col)`.

So `de_profile_trans` is declared without `STRICT`, and the NULL branch is
explicit:

```c
if (PG_ARGISNULL(1))
{
    /* This branch is the reason the SQL declaration omits STRICT. */
    st->nulls++;
}
```

Once a function is non-strict, **checking `PG_ARGISNULL` before touching an
argument becomes your responsibility**. `PG_GETARG_*` on a NULL argument returns
garbage, not NULL; the type system will not save you.

`de_profile_final` is non-strict for a different reason. With zero input rows the
executor never calls the transition function at all, so the state stays NULL. A
strict final function would be skipped and the aggregate would return SQL NULL —
forcing every caller to special-case the empty table. Instead:

```c
st = PG_ARGISNULL(0) ? NULL : (ProfileState *) PG_GETARG_POINTER(0);
```

and a NULL state emits a well-formed zero profile:

```sql
SELECT de_profile(name) FROM customers WHERE false;
```
```
 {"n": 0, "nulls": 0, "max_len": null, "min_len": null, "samples": []}
```

The all-NULL input case takes the same path through `min_len < 0`: lengths are
`null` because no value ever had a length, which is honestly different from `0`.

## 8. Polymorphism

The aggregate is declared over `anyelement`, so one definition serves every type.
The concrete type is not known until runtime, and the C code asks for it per
call site:

```c
valtype = get_fn_expr_argtype(fcinfo->flinfo, 1);
getTypeOutputInfo(valtype, &outfunc, &typisvarlena);
str = OidOutputFunctionCall(outfunc, PG_GETARG_DATUM(1));
```

- **`get_fn_expr_argtype`** reads the resolved type OID off the parsed expression
  tree that `flinfo` points at. It can return `InvalidOid` when there is no
  expression to read (a directly-invoked function, for instance), which is why
  the code checks.
- **`getTypeOutputInfo`** looks up that type's output function in `pg_type` —
  the very same function `psql` uses to render the value.
- **`OidOutputFunctionCall`** invokes it, yielding a `char *`.

Routing through the output function is what makes `de_profile` work on `int`,
`text`, `timestamptz`, or a type you define in Lesson 05, without knowing
anything about any of them. The test exercises exactly that: the same aggregate
over `customers.id` (an `int`) yields `samples` of `["1","2","3","4","5"]`.

Two consequences to be honest about.

**It costs one text conversion per row.** For a profiling tool run occasionally
that is a fair trade for universality. In an aggregate on a hot path it would not
be — there you would branch on the type OID and read the datum directly, caching
the lookup in `fcinfo->flinfo->fn_extra`.

**Lengths are measured in characters, not bytes.** `pg_mbstrlen(str)` respects
the database encoding, so `'Café'` reports a `max_len` of 4 (it is 5 bytes in
UTF-8). `strlen` would have reported 5, and the profile of any table containing
non-ASCII text would be subtly wrong.

## 9. Cliffhanger: why this will not go parallel

`de_profile` has a `COMBINEFUNC`. It is declared `PARALLEL = SAFE`. All three
support functions are `PARALLEL SAFE`. Everything looks ready. Force parallelism
on as hard as the planner allows:

```sql
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;

EXPLAIN (COSTS OFF) SELECT de_profile(v) FROM big;
```
```
 Aggregate
   ->  Gather
         Workers Planned: 2
         ->  Parallel Seq Scan on big
```

The *scan* went parallel. The **aggregation did not**. There is a plain
`Aggregate` sitting above the `Gather`, meaning every one of those 50 000 rows is
shipped to the leader and profiled there, single-threaded.

Compare a built-in aggregate under the identical settings:

```sql
EXPLAIN (COSTS OFF) SELECT count(v) FROM big;
```
```
 Finalize Aggregate
   ->  Gather
         Workers Planned: 2
         ->  Partial Aggregate
               ->  Parallel Seq Scan on big
```

`Partial Aggregate` under the `Gather`, `Finalize Aggregate` above it. That is
what partial aggregation looks like, and it is what `COMBINEFUNC` exists for.

**Why the planner refuses — and why the obvious explanation is wrong.**

The tempting story is: parallel workers are separate OS processes, our state is
`STYPE = internal` (a pointer into one process's private heap), a pointer is
meaningless in another address space, so there is nothing to ship. That story is
memorable, it is *almost* right, and it is not the planner's rule.

Test it. Take the process boundary away entirely — no parallelism at all — and
force partial aggregation a different way, through partitionwise aggregation:

```sql
CREATE TABLE pw(k int, v int) PARTITION BY RANGE (k);
CREATE TABLE pw1 PARTITION OF pw FOR VALUES FROM (0)   TO (100);
CREATE TABLE pw2 PARTITION OF pw FOR VALUES FROM (100) TO (200);
INSERT INTO pw SELECT g % 200, g FROM generate_series(1, 20000) g;
ANALYZE pw;

SET max_parallel_workers_per_gather = 0;   -- one process. no workers at all.
SET enable_partitionwise_aggregate = on;
```

```
EXPLAIN SELECT sum(v) FROM pw;                 EXPLAIN SELECT de_profile(v) FROM pw;
 Finalize Aggregate                             Aggregate
   ->  Append                                     ->  Append
         ->  Partial Aggregate
         ->  Partial Aggregate
```

Single process, no shared memory, nothing to ship anywhere — and `de_profile`
*still* gets no partial path. So the address-space story cannot be the reason.

The real rule is narrower: PostgreSQL only ever builds a partial aggregate via
`AGGSPLIT_INITIAL_SERIAL`, a split whose name gives it away. That split
serializes the transition state, and for `STYPE = internal` serializing requires
a `SERIALFUNC`. No serialfunc, no split, no partial path — whatever the reason
you wanted one. The process boundary is the most common *motivation* for the
rule, not the rule itself.

`PARALLEL = SAFE` was never the missing piece; it only ever promised the
functions have no side effects.

The test asserts this on purpose:

```sql
SELECT count(*) = 0 AS ok FROM plan_lines WHERE l LIKE '%Partial Aggregate%';
```
```
 ok
----
 t
```

An assertion that something *doesn't* happen is worth writing when the reason it
doesn't is the thing you are trying to teach.

(The idiom around it is worth stealing: `EXPLAIN` cannot be used as a subquery,
so the test drives it from a `DO` block that loops `FOR r IN EXPLAIN ...` and
inserts each line into a temp table. Lessons 04 and 05 reuse it.)

**What is missing** is a pair of functions that convert the state to and from a
flat, shippable form:

| | |
|---|---|
| `SERIALFUNC` | `internal → bytea` — flatten a partial state for transport |
| `DESERIALFUNC` | `bytea, internal → internal` — rebuild it in the leader |

With those two declared, the planner will happily choose `Partial Aggregate` and
call your `COMBINEFUNC` for real. **Lesson 04 adds exactly that**, to an
aggregate whose state is a fixed 4 KB HyperLogLog sketch — a state that is
*designed* to be a flat byte array precisely because it has to cross a process
boundary.

Worth noticing before you move on: our `COMBINEFUNC` is written and correct, and
in this lesson it is also **dead code**. Nothing in the test can reach it. That is
a fair description of a lot of aggregate code in the wild — written for a partial
path the planner never takes. Lesson 04 is where it wakes up.

## 10. Using this for real

"I just got handed a database." `de_profile` is polymorphic and returns `jsonb`,
which means it can be applied to a column whose name you only learn at runtime —
so one `DO` block can profile *every* text column in a schema.

The schema you have been handed (55 000 rows, seven text columns, no
documentation):

```sql
CREATE EXTENSION de_profile;
CREATE SCHEMA crm;

CREATE TABLE crm.contact(
  id int primary key, email varchar(64), full_name text, phone text, notes text);
INSERT INTO crm.contact
SELECT i,
       left('contact.' || i || '.' || repeat('x', i % 60) || '@example-corp.invalid', 64),
       'Person ' || i,
       CASE WHEN i % 3 = 0 THEN '+49 30 ' || (1000000 + i)
            WHEN i % 3 = 1 THEN '030-'    || (1000000 + i) END,
       CASE WHEN i % 25 = 0 THEN 'follow up in Q' || (1 + i % 4) END
FROM generate_series(1, 50000) i;

CREATE TABLE crm.account(
  id int primary key, name text, country_code varchar(2), legacy_ref text);
INSERT INTO crm.account
SELECT i, 'Account ' || i, (ARRAY['DE','FR','NL','SE'])[1 + i % 4], NULL
FROM generate_series(1, 5000) i;
```

`information_schema.columns` supplies the loop; `format()` with `%I` and `%L`
builds each query safely:

```sql
CREATE TABLE profile_out(tbl text, col text, declared_max int, prof jsonb);

DO $$
DECLARE r record;
BEGIN
  FOR r IN
    SELECT table_name, column_name, character_maximum_length AS declared_max
    FROM information_schema.columns
    WHERE table_schema = 'crm'
      AND data_type IN ('text', 'character varying', 'character')
    ORDER BY table_name, ordinal_position
  LOOP
    EXECUTE format(
      'INSERT INTO profile_out SELECT %L, %L, %L::int, de_profile(%I) FROM crm.%I',
      r.table_name, r.column_name, r.declared_max, r.column_name, r.table_name);
  END LOOP;
END $$;

SELECT tbl, col,
       (prof->>'n')::int       AS n,
       (prof->>'nulls')::int   AS nulls,
       round(100.0 * (prof->>'nulls')::int / (prof->>'n')::int, 1) AS pct_null,
       (prof->>'min_len')::int AS min_len,
       (prof->>'max_len')::int AS max_len,
       declared_max
FROM profile_out ORDER BY pct_null DESC, tbl, col;
```
```
   tbl   |     col      |   n   | nulls | pct_null | min_len | max_len | declared_max
---------+--------------+-------+-------+----------+---------+---------+--------------
 account | legacy_ref   |  5000 |  5000 |    100.0 |         |         |
 contact | notes        | 50000 | 48000 |     96.0 |      15 |      15 |
 contact | phone        | 50000 | 16667 |     33.3 |      11 |      14 |
 account | country_code |  5000 |     0 |      0.0 |       2 |       2 |            2
 account | name         |  5000 |     0 |      0.0 |       9 |      12 |
 contact | email        | 50000 |     0 |      0.0 |      32 |      64 |           64
 contact | full_name    | 50000 |     0 |      0.0 |       8 |      12 |
```

**68 ms** for the whole `DO` block — one sequential scan per table, seven
profiles.

Three actionable findings, none of which required knowing anything about the
schema:

1. **`account.legacy_ref` is 100 % NULL.** A dead column. Nothing writes it;
   nothing can read anything from it.
2. **`contact.notes` is 96 % NULL *and* `min_len = max_len = 15`.** Every value
   is the same length, and `samples` shows why — `["follow up in Q2", "follow up
   in Q3", "follow up in Q4", "follow up in Q1"]`, four distinct values in a
   `text` column. That is an enum wearing free text.
3. **`contact.email` has `max_len = 64` and `declared_max = 64`.** A column
   whose longest value sits exactly on its declared limit is a truncation
   suspect, so ask directly:

   ```sql
   SELECT count(*) AS at_limit,
          count(*) FILTER (WHERE email NOT LIKE '%.invalid') AS truncated_looking
   FROM crm.contact WHERE length(email) = 64;
   ```
   ```
    at_limit | truncated_looking
   ----------+-------------------
       25637 |             24804
   ```

   **24 804 addresses lost their domain suffix on the way in.** `max_len` did
   not find this; it told you where to point the next query.

One honest limitation: `samples` holds the first five *distinct* values in
encounter order, not a random sample, so for `email` it shows five short early
rows and reveals nothing about the truncated tail. The samples suggest what a
column is; `min_len`/`max_len`/`nulls` are what you actually reason from.

Cleanup:

```sql
DROP TABLE profile_out; DROP SCHEMA crm CASCADE; DROP EXTENSION de_profile;
```

## 11. Exercises

**(a) Add `distinct_sample_overflow`.**
A profile that says `"samples": ["a","b","c","d","e"]` cannot be distinguished
from one where the column had five distinct values and one where it had five
million. Add a `bool overflow` to `ProfileState`, set it in
`profile_add_sample` when a *new* value arrives and the list is already full,
and emit it as a JSON key.

Watch the two subtleties. The early return in `profile_add_sample` currently
fires before the duplicate scan, so you must reorder: a value already in the list
is not an overflow. And `de_profile_combine` has to OR the flag across states —
plus set it when merging `s2`'s samples overflows `s1`'s list.

**(b) Change `PROFILE_MAX_SAMPLES` and watch the state grow.**
`sizeof(ProfileState)` is 72 bytes at 5 samples and 160 at 16 — the array is
`char *`, so each extra slot is 8 bytes of struct plus whatever the `pstrdup`'d
string costs in the aggregate context. Now multiply by the number of groups in a
`GROUP BY` over a high-cardinality key: a `HashAggregate` holds **one live state
per group**, all at once, and when the total exceeds `work_mem` it spills to
disk. Bounded per-group state is not a stylistic preference; it is what keeps a
`GROUP BY` over a million keys from becoming a disk-sort. Set it to 500, profile
a wide table grouped by a high-cardinality column, and compare `EXPLAIN
(ANALYZE, BUFFERS)`.

**(c) Break it on purpose — the most instructive fifteen minutes here.**
In `profile_state_new`, delete the two `MemoryContextSwitchTo` calls so the
`palloc0` lands in the per-tuple context:

```c
/* st = (ProfileState *) palloc0(...) with no context switch */
```

Rebuild, and run the profile over `customers` (5 rows), then over `big`
(50 000 rows). Note what you get: not an error, not a crash — wrong numbers, and
*different* wrong numbers at different scales. Then put the switch back and
remove only the one in `profile_add_sample`, so the struct is safe but the sample
strings are not. Read the samples that come back.

This is the whole reason section 6 exists. A bug class that announces itself with
a segfault is a bug you fix in an afternoon. One that announces itself with
believable numbers is one you ship.
