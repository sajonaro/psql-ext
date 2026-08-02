# Lesson 01 — Scalar Functions

`de_normkey(text) → text`: fold a string into a stable join/dedup key. One C
function, one pass over the bytes, and the three declarations that tell the
planner what it is allowed to assume about it.

## 1. The problem

The same company arrives from two systems spelled two different ways. The CRM
export has `'  Café  Ltd. '`; the ERP export has `'CAFE LTD'`. They are the same
counterparty. A plain equality join disagrees:

```sql
CREATE TEMP TABLE crm(name text);
CREATE TEMP TABLE erp(name text);
INSERT INTO crm VALUES ('  Café  Ltd. ');
INSERT INTO erp VALUES ('CAFE LTD');

SELECT c.name, e.name FROM crm c JOIN erp e ON c.name = e.name;
```
```
 name | name
------+------
(0 rows)
```

Leading and trailing whitespace, a doubled inner space, an accent, a case
difference and a trailing period are five separate reasons for that join to miss.
Normalizing both sides first collapses all five at once:

```sql
SELECT c.name AS crm, e.name AS erp, de_normkey(c.name) AS key
FROM crm c JOIN erp e ON de_normkey(c.name) = de_normkey(e.name);
```
```
      crm      |   erp    |   key
---------------+----------+----------
   Café  Ltd.  | CAFE LTD | cafe ltd
(1 row)
```

You *can* write this in SQL — `trim(regexp_replace(lower(translate(...)), ...))`
— but every nested call materializes another intermediate string, and the accent
table becomes an unreadable pair of `translate()` arguments that no one dares
edit. In C it is a single loop over the input bytes appending into one output
buffer.

A word on scope, because a normalizer that silently does the wrong thing is
worse than none. `de_normkey` folds the Latin-1 accented letters, lowercases
ASCII, treats everything that is not a letter or digit as a **separator**,
collapses separator runs to one space and trims the ends. There is exactly one
rule for non-alphanumerics and it applies to all of them: punctuation is a
separator, so `'A/S'` becomes `'a s'` and will not match `'AS'`; and because this
is deliberately *not* a Unicode normalization, every character outside Latin-1 is
a separator too — `'ab中cd'` becomes `'ab cd'`, not `'abcd'`, and `'日本 ok'`
becomes `'ok'`. Know which of those matter for your data before you build an
index on it.

## 2. Run it

```bash
make lesson N=01
```

Expected: `All 1 tests passed.`

That target compiles `src/de_normkey.c` inside the container, `make install`s
`de_normkey.so` and the SQL script into the running server, then runs
`test/sql/de_normkey.sql` through `pg_regress`, diffing the output byte-for-byte
against `test/expected/de_normkey.out`.

## 3. The diagram

![V1 calling convention](v1-call.svg)

Read it top to bottom as one row being evaluated.

`SELECT de_normkey(c) FROM t` reaches the executor, which checks the **STRICT**
flag first. If the argument is NULL the executor returns NULL immediately and
never enters our code — which is why `de_normkey.c` contains no `PG_ARGISNULL`
check. Adding one would be unreachable.

For a non-NULL argument the executor builds a `FunctionCallInfo`: a small struct
holding `flinfo` (cached metadata about the function, including the resolved
function pointer), the argument `Datum`s, and a parallel `isnull` flag per
argument. That struct is the *entire* interface — every V1 function in
PostgreSQL, from `int4pl` to your own, receives exactly this and returns a
`Datum`.

Inside `de_normkey`, `PG_GETARG_TEXT_PP(0)` turns `args[0].value` into a usable
`text *`, detoasting it if necessary. What comes back is a length header plus
bytes with **no NUL terminator**, so the loop is bounded by a computed `end`
pointer rather than by a sentinel. The loop folds, lowercases, drops and
collapses in one pass into a `StringInfo`, and `cstring_to_text_with_len` copies
that buffer into a result varlena. `PG_RETURN_TEXT_P` casts the pointer back to a
`Datum` for the executor.

The dashed box on the right is the part with no arrows *into* your code: every
allocation on this path came from the current memory context, and the executor
resets that context after the row is processed. Nothing in this diagram is ever
`pfree`d by hand.

## 4. Datum, varlena and TOAST

A **`Datum`** is one machine word — 64 bits on any platform you care about. It is
not a tagged union and carries no type information; the function's `pg_proc` row
already established the types, so a `Datum` is just "the value, however this type
chooses to fit into a word". For **pass-by-value** types (`int4`, `bool`,
`float8` on 64-bit builds) the word *is* the value. For **pass-by-reference**
types (`text`, `numeric`, arrays, and anything variable-length) the word is a
pointer to the real data. That is the whole of it, and it is why the accessor
macros come in pairs: `PG_GETARG_INT32` reads the word, `PG_GETARG_TEXT_PP`
interprets it as a pointer.

A **varlena** ("variable-length array") is the layout every pass-by-reference
variable-length type shares: a length header followed by the payload. `text` is a
varlena, which is why it has no NUL terminator — the length is authoritative, and
a `text` value is perfectly allowed to contain a `\0` byte in the middle. Treating
`VARDATA_ANY(arg)` as a C string and handing it to `strlen` is the single most
common beginner bug in extension code. This is also why the result is built with
`cstring_to_text_with_len(out.data, out.len)` rather than `cstring_to_text`: we
already know the exact length, and we should not depend on the buffer being
NUL-terminated.

The header itself has two forms. Values under 127 bytes use a **1-byte header**
to avoid wasting three bytes on short strings; larger values use the 4-byte form.
`VARDATA_ANY` and `VARSIZE_ANY_EXHDR` are the accessors that handle either.

**TOAST** (The Oversized-Attribute Storage Technique) is what PostgreSQL does
when a value will not fit comfortably in an 8 kB heap page. It compresses the
value, and if that is still not enough it slices it into chunks in a side table,
leaving an 18-byte pointer in the tuple. A tuple you read from disk can therefore
contain a `text` value that is *not actually there*.

This is exactly what `PG_GETARG_TEXT_PP` handles for you. The `_PP` suffix means
"**p**acked, **p**ointer": it detoasts the value if it is compressed or stored
out of line, and it accepts the short header form without normalizing it. The
older `PG_GETARG_TEXT_P` also detoasts, but additionally forces a copy into the
4-byte-header form — pure overhead here, since `VARDATA_ANY`/`VARSIZE_ANY_EXHDR`
cope with both. **Use `_PP` with the `_ANY` macros; use `_P` with `VARDATA`/
`VARSIZE`. Mixing the two families is how you read a length from the wrong
offset.** Never dereference `PG_GETARG_*` output without one of these macros:
reaching into a raw argument pointer means reading a TOAST pointer as if it were
text.

One include note specific to modern PostgreSQL: `VARDATA_ANY` and friends live in
`varatt.h`. Through PostgreSQL 15 that header came in for free via `postgres.h`;
from PostgreSQL 16 it must be included explicitly, which is why `de_normkey.c`
has `#include "varatt.h"`. Omitting it on PG 16+ produces "implicit declaration
of function 'VARDATA_ANY'" and a pointer initialized from an `int`.

## 5. Memory contexts

PostgreSQL does not use bare `malloc`/`free` in backend code. It allocates from a
tree of **memory contexts**, and `palloc` always allocates from
`CurrentMemoryContext`. Freeing is normally done wholesale: resetting or deleting
a context releases everything ever allocated in it, in one operation, with no
per-chunk bookkeeping.

For a scalar function called once per row, `CurrentMemoryContext` on entry is the
**per-tuple context** (`ExprContext`'s `ecxt_per_tuple_memory`). The executor
resets it after each row. So `initStringInfo(&out)` and the result varlena both
get reclaimed automatically once the row has been consumed, and `de_normkey`
contains no cleanup code at all. That is the intended style: cleanup is a
property of the context, not a discipline you must maintain at every return path
— including the paths taken when an error is raised.

Two ways this bites you:

**Allocating long-lived state in a short-lived context.** Anything that must
survive past the current row — a cache, the state of a set-returning function
across calls, a compiled regex you want to reuse — must be allocated in a context
that lives long enough (`fn_mcxt`, `multi_call_memory_ctx`, or `TopMemoryContext`),
by switching to it with `MemoryContextSwitchTo` first. Keep a pointer into the
per-tuple context past the reset and you have a use-after-free that typically
shows up as garbled strings or a crash *several rows later*, far from the cause.

**Freeing something the context owns.** `pfree`ing a value you did not allocate —
most classically, the argument you received, or a value you returned — sets up a
double free when the context is reset. As a rule: `pfree` only inside a long-lived
loop where you are producing genuine garbage that would otherwise accumulate. In
a per-row function, never.

## 6. The three planner promises

`sql/de_normkey--1.0.sql` declares the function `IMMUTABLE STRICT PARALLEL SAFE`.
None of these are checked by the server. They are assertions the planner trusts,
and lying does not raise an error — it silently produces wrong results.

| Marker | What it buys | What a false declaration costs |
|---|---|---|
| `IMMUTABLE` | Constant-folding at plan time, and eligibility for expression indexes. | Corrupt indexes. |
| `STRICT` | The call is skipped entirely for NULL input; your C never sees a NULL argument. | Wrong results, or a NULL-pointer crash. |
| `PARALLEL SAFE` | The function may run inside a parallel worker. | Errors or corruption in parallel plans. |

**`IMMUTABLE`** — same input, same output, forever, with no dependence on the
database, the configuration or the clock. This is what allows
`CREATE INDEX ON customers (de_normkey(name))`: the index stores precomputed
results, so if the function's output ever changes, the index becomes a set of
lies. It is also why `de_normkey.c` hand-rolls `is_ascii_alnum` and `ascii_lower`
instead of calling `isalnum`/`tolower` from `<ctype.h>`. Those consult the process
locale. Restart the server under a different `LC_CTYPE` and a locale-dependent
"immutable" function starts folding differently — but the index still holds rows
keyed by the *old* answers. Queries then silently miss rows, and nothing reports
an error, because the planner did what you told it was safe. `REINDEX` is the
only cure, and only if you notice.

**`STRICT`** (equivalently `RETURNS NULL ON NULL INPUT`) — the executor returns
NULL without calling you when any argument is NULL. It is a performance win and,
more importantly, it removes a whole class of bug: `PG_GETARG_TEXT_PP(0)` on a
NULL argument dereferences a meaningless `Datum`. Drop `STRICT` from the
declaration but keep the C unchanged, and the first NULL in the column takes the
backend down.

**`PARALLEL SAFE`** — no side effects, no writes, no dependence on backend-local
state that a worker would not share. `de_normkey` qualifies: it reads its
argument and allocates from the current context, nothing more. A function that
touched a static variable, wrote to a table, or used a temp-table sequence would
be `PARALLEL UNSAFE`; mark it safe anyway and a parallel plan will either error
out at runtime or, worse, produce results that depend on how many workers the
planner happened to choose.

## 7. Errors

Raising an error from C is `ereport`:

```c
ereport(ERROR,
        (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
         errmsg("delimiter must not be empty")));
```

`ereport` takes a severity plus a variable list of auxiliary calls — `errcode`,
`errmsg`, and optionally `errdetail`, `errhint`, `errposition`. **Always supply an
`errcode`.** Clients, drivers and PL/pgSQL `EXCEPTION` blocks branch on the
SQLSTATE, and an error raised without one defaults to `ERRCODE_INTERNAL_ERROR`
(XX000), which tells everyone downstream "the server has a bug" when what you
meant was "your argument was invalid".

`elog` is the terse form — `elog(ERROR, "unexpected node type %d", type)`. It
takes no error code and its message is not translated, which makes it correct for
**internal "can't happen" assertions** and wrong for anything a user can trigger.
Use `ereport` for user-facing errors; use `elog` where you are documenting an
invariant.

The part that changes how you write code: **`ereport(ERROR, ...)` does not
return.** It performs a non-local exit — a `longjmp` back to the nearest enclosing
error handler, usually the transaction abort path. Nothing after it in your
function runs, and no local cleanup code you wrote gets a chance to execute.

This is safe for `palloc`'d memory, because aborting resets the contexts and
reclaims all of it. It is *not* safe for anything a memory context does not own:
an open file descriptor, a `malloc`'d buffer, a lock or a temporary file. Those
must be released in a `PG_TRY` / `PG_FINALLY` block:

```c
fd = OpenTransientFile(path, O_RDONLY);
PG_TRY();
{
    /* work that might ereport(ERROR) */
}
PG_FINALLY();
{
    CloseTransientFile(fd);
}
PG_END_TRY();
```

`de_normkey` needs none of this — it owns no resource outside a memory context,
which is the position you should try to stay in.

Severities below `ERROR` do return normally: `WARNING` and `NOTICE` send a message
to the client and continue, `LOG` writes to the server log. Above it, `FATAL`
terminates the session and `PANIC` restarts the whole cluster — neither belongs in
extension code.

## 8. Using this for real

Deduplicating a customer table assembled from two CRMs: 400 000 rows,
100 000 real companies, each arriving four times in four spellings.

```sql
CREATE EXTENSION de_normkey;

CREATE TABLE customers(id serial primary key, src text, name text);

INSERT INTO customers(src, name)
SELECT v.src, v.name FROM generate_series(1, 100000) i,
LATERAL (VALUES
  ('crm_a', '  Acme ' || i || '  Café  Ltd. '),
  ('crm_a', 'Acme '   || i || ' Café-Ltd'),
  ('crm_b', 'ACME '   || i || ' CAFE LTD'),
  ('crm_b', 'acme-'   || i || ', cafe ltd.')
) AS v(src, name);

ANALYZE customers;
```

### (a) The naive join finds nothing

```sql
SELECT count(*) FROM customers a JOIN customers b ON a.name = b.name
WHERE a.src = 'crm_a' AND b.src = 'crm_b';
```
```
 count
-------
     0
```

Zero — not "some", and no error. The pipeline simply reports that the two
systems share no customers.

### (b) `de_normkey` collapses them

```sql
SELECT count(*) FROM customers a JOIN customers b
  ON de_normkey(a.name) = de_normkey(b.name)
WHERE a.src = 'crm_a' AND b.src = 'crm_b';
```
```
 count
--------
 400000
```
```sql
SELECT count(*) AS rows, count(DISTINCT name) AS distinct_names,
       count(DISTINCT de_normkey(name)) AS distinct_entities FROM customers;
```
```
  rows  | distinct_names | distinct_entities
--------+----------------+-------------------
 400000 |         400000 |            100000
```

400 000 matched pairs (2 × 2 per company), and 400 000 "distinct" names resolve
to exactly the 100 000 companies really present.

### (c) The expression index is used

`IMMUTABLE` is what makes this legal — the planner will only index an expression
it is promised is stable.

```sql
CREATE INDEX customers_normkey_idx ON customers (de_normkey(name));
ANALYZE customers;
EXPLAIN (ANALYZE, COSTS OFF, BUFFERS)
SELECT src, name FROM customers WHERE de_normkey(name) = 'acme 42 cafe ltd';
```
```
 Index Scan using customers_normkey_idx on customers (actual time=0.028..0.030 rows=4 loops=1)
   Index Cond: (de_normkey(name) = 'acme 42 cafe ltd'::text)
   Buffers: shared hit=1 read=3
 Execution Time: 0.047 ms
```

The same query with `enable_indexscan` and `enable_bitmapscan` off:

```
 Seq Scan on customers (actual time=0.067..158.751 rows=4 loops=1)
   Filter: (de_normkey(name) = 'acme 42 cafe ltd'::text)
   Rows Removed by Filter: 399996
   Buffers: shared hit=3054
 Execution Time: 158.763 ms
```

Four buffers against 3 054 — the seq scan evaluates `de_normkey` 400 000 times
to find 4 rows, which is the 161 ms in the table below. The index costs 6 624 kB
on a 24 MB heap.

### (d) The measured comparison against the SQL pipeline

Five runs of each expression in one session, warm cache,
`max_parallel_workers_per_gather = 0` so everything is single-threaded, median
reported. The SQL version is the honest equivalent — verified to return
**0 disagreements** against `de_normkey` over all 400 000 rows:

```sql
SELECT count(de_normkey(name)) FROM customers;

SELECT count(btrim(regexp_replace(lower(translate(name,
  'ÀÁÂÃÄÅÇÈÉÊËÌÍÎÏÑÒÓÔÕÖÙÚÛÜÝàáâãäåçèéêëìíîïñòóôõöùúûüýÿ',
  'AAAAAACEEEEIIIINOOOOOUUUUYaaaaaaceeeeiiiinooooouuuuyy')),
  '[^a-z0-9]+', ' ', 'g'))) FROM customers;
```

| Expression over 400 000 rows | Median |
|---|---|
| `de_normkey(name)` | **161.5 ms** |
| `btrim(regexp_replace(lower(translate(...))))` | **4347.9 ms** |
| `lower(name)` alone (floor) | 185.3 ms |
| `regexp_replace(lower(name), …)`, no accent folding | 1400.7 ms |

**27x.** But read the last two rows before quoting that number: `translate()`
over a 52-character table is the dominant term at roughly 2.9 s, and the regexp
is another 1.2 s. Drop accent folding and the gap narrows to **8.7x** — still
large, and now for a function that is silently wrong on `Café`. Note also that
`de_normkey` does the whole job for *less* than `lower()` alone costs (161.5 ms
vs 185.3 ms), because one C pass writing into one buffer is already at the floor
of what any per-row text function pays.

The slow rows drift ±10 % between sessions here; read the orders of magnitude,
not the digits.

Cleanup:

```sql
DROP TABLE customers; DROP EXTENSION de_normkey;
```

## 9. Exercises

**(a) Add `de_normkey_ascii()` that rejects non-ASCII input.**
Write a second C function that behaves like `de_normkey` but calls
`ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg(...)))` the
moment it sees a byte `>= 0x80`, naming the offending byte offset in the message.
Declare it in a new `sql/de_normkey--1.0--1.1.sql` upgrade script plus a matching
`--1.1.sql` full-install script, list both in `DATA`, and bump `default_version`.
Then assert the error in the regression test — `pg_regress` compares the `ERROR:`
line like any other output, so a raised error is a perfectly testable outcome.
While you are there, notice that you did not have to free the `StringInfo` you had
already allocated before raising: the abort reclaims it.

**(b) Build an expression index and prove it is used.**

```sql
CREATE TABLE customers(id serial, name text);
INSERT INTO customers(name) SELECT 'Cust '||g FROM generate_series(1,20000) g;
CREATE INDEX ON customers (de_normkey(name));
ANALYZE customers;
EXPLAIN (COSTS OFF) SELECT * FROM customers WHERE de_normkey(name) = 'cust 500';
```

You should see:

```
 Index Scan using customers_de_normkey_idx on customers
   Index Cond: (de_normkey(name) = 'cust 500'::text)
```

The `Index Cond` line is the proof: the planner recognized that the indexed
expression matches the one in the `WHERE` clause. This only works because the
function is `IMMUTABLE`.

**(c) Change the declaration to `VOLATILE` and watch what the planner stops
doing.** Keep the table from (b) and run:

```sql
ALTER FUNCTION de_normkey(text) VOLATILE;
EXPLAIN (COSTS OFF) SELECT * FROM customers WHERE name = de_normkey('  CUST  500 ');
ALTER FUNCTION de_normkey(text) IMMUTABLE;
EXPLAIN (COSTS OFF) SELECT * FROM customers WHERE name = de_normkey('  CUST  500 ');
```

```
 Filter: (name = de_normkey('  CUST  500 '::text))   -- VOLATILE
 Filter: (name = 'cust 500'::text)                   -- IMMUTABLE
```

Under `IMMUTABLE` the planner **constant-folds** the call: the function runs once,
at plan time, and the literal result is baked into the plan. Under `VOLATILE` it
must survive into execution and be re-evaluated for all 20 000 rows. Then try to
build a new index while it is `VOLATILE`:

```sql
CREATE INDEX bad_idx ON customers (de_normkey(name));
```
```
ERROR:  functions in index expression must be marked IMMUTABLE
```

Now the part worth sitting with. Re-run the *indexed* query from (b) while the
function is marked `VOLATILE`:

```sql
EXPLAIN (COSTS OFF) SELECT * FROM customers WHERE de_normkey(name) = 'cust 500';
```

The index scan is **still there**. PostgreSQL refuses to *create* an index on a
non-`IMMUTABLE` function, but it never re-validates an index that already exists,
and it does not rebuild one when volatility changes. That asymmetry is the exact
shape of the hazard in section 6: the check happens once, at `CREATE INDEX` time,
on your say-so. If the promise was false — or stops being true later, as with a
locale-dependent fold and a server restart — nothing tells you. The index quietly
keeps answering from precomputed results that no longer match what the function
returns.
