# Lesson 02 — Set-Returning Functions

`de_split_line(text, text) → SETOF (idx int, val text)`: explode one delimited
string into numbered rows. It is implemented **twice** in `src/de_split.c` — once
value-per-call, once materialize — because the interesting thing about a
set-returning function is not what it returns but *how* it hands the rows back.

## 1. The problem

Raw ingest tables are full of columns that are really several columns wearing a
trench coat. A landing table for a pipe-delimited feed looks like this:

```sql
CREATE TEMP TABLE raw(id int, line text);
INSERT INTO raw VALUES (1, 'p|q'), (2, 'r');
```

You want rows, one per field, with the field's **position** preserved — because
in a delimited file position *is* the schema. Column 3 is the amount whether or
not columns 1 and 2 happened to be empty on this line.

`de_split_line` gives you exactly that, and composes in the `FROM` clause:

```sql
SELECT r.id, s.idx, s.val
FROM raw r, LATERAL de_split_line(r.line, '|') s
ORDER BY r.id, s.idx;
```
```
 id | idx | val
----+-----+-----
  1 |   1 | p
  1 |   2 | q
  2 |   1 | r
(3 rows)
```

The split semantics deliberately match `string_to_array`: an empty input is one
empty field, and empty fields between consecutive delimiters are **preserved**,
never skipped. `'x;y;;z'` is four fields, the third of which is `''`. A splitter
that collapses empty fields silently shifts every column after the gap, which is
the kind of bug that shows up as a rounding error in a report six weeks later.

## 2. Run it

```bash
make lesson N=02
```

Expected: `All 1 tests passed.`

That compiles `src/de_split.c` in the container, installs `de_split.so` plus the
SQL script into the running server, then runs `test/sql/de_split.sql` through
`pg_regress`, diffing the output byte-for-byte against
`test/expected/de_split.out`.

## 3. The diagram

![SRF modes](srf-modes.svg)

Left column: the executor calls your function *N+1* times, and each call returns
one row plus "call me again". Right column: the executor calls you once, you fill
a tuplestore, and every row exists before the caller reads the first one.

**Which to pick.** Value-per-call when the result set can be large, when the
caller might `LIMIT`, or when rows are cheap to produce one at a time — your
function's own memory stays flat. (Whether the *caller* actually gets to stop
early depends on which executor node consumes you; section 7 shows that a
`Function Scan` does not. Read the diagram's "caller may stop early" as a
property of the protocol, not a guarantee of every call site.) Materialize when the set is small and
naturally bounded, when you already have the rows in hand, or when the control
flow would otherwise turn into a hand-rolled state machine. For splitting one
line, either is fine and the materialize version is a third the code; the reason
to know the value-per-call protocol is the day the function returns ten million
rows.

## 4. Value-per-call, step by step

The shape is a single C function that is re-entered once per output row and must
remember where it was.

**`SRF_IS_FIRSTCALL()`** is true exactly once per set. Inside that branch,
`SRF_FIRSTCALL_INIT()` creates the `FuncCallContext` — the per-set scratchpad
that the SRF macros carry between calls.

**`funcctx->multi_call_memory_ctx`** is the critical detail of this lesson. The
memory context that is current when your function is entered is the **per-tuple
context**, and the executor resets it between calls. Anything you allocate there
and then read on the *next* call is a use-after-free. So the first-call branch
does:

```c
oldctx = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
st = split_text(PG_GETARG_TEXT_PP(0), PG_GETARG_TEXT_PP(1));
...
MemoryContextSwitchTo(oldctx);
```

`multi_call_memory_ctx` lives exactly as long as the set does, and
`SRF_RETURN_DONE` deletes it. Note the failure mode if you skip the switch:
`palloc` succeeds, the first row is correct, and the corruption only appears on
call 2 as *garbage field values* — not as a clean crash. It will also often look
fine in a 3-field test and break on a 3000-field one, because whether the reset
memory has been reused yet is luck. Allocate per-set state in the wrong context
and the bug you get is a heisenbug.

**`call_cntr` and `max_calls`** are the loop counter and bound, both maintained
in the `FuncCallContext`. Setting `max_calls = st->nfields` on the first call is
what makes the rest of the function a simple `if (call_cntr < max_calls)`. They
are a convenience, not a requirement — a function that does not know its row
count in advance ignores `max_calls` and decides for itself when to finish.

**`SRF_RETURN_NEXT(funcctx, datum)`** returns one row and sets the flag that
tells the executor to call again; it increments `call_cntr` for you.
**`SRF_RETURN_DONE(funcctx)`** ends the set and tears down
`multi_call_memory_ctx`. Every path out of the function must go through one of
the two.

One consequence worth internalizing: the executor is allowed to abandon a set
part-way. An early `LIMIT`, a `NestLoop` rescan or an error in a sibling
expression can all end the scan without your function ever reaching
`SRF_RETURN_DONE`. That is survivable here only because everything we own lives
in `multi_call_memory_ctx`, which the executor deletes on shutdown either way.
**Never treat `SRF_RETURN_DONE` as the place to release a resource a memory
context does not own** — a file descriptor or a lock acquired on the first call
can leak on any of those paths. See section 7 for which callers actually stop
early; it is fewer than you would expect.

## 5. Composite results: TupleDesc, blessing, and heap_form_tuple

Returning `SETOF record` means returning rows with more than one column, and a
row needs a description of its own shape.

A **`TupleDesc`** is that description: the number of attributes, and for each one
its type OID, typmod, length and name. The executor needs it to interpret the
`Datum` array you hand back.

**`get_call_result_type(fcinfo, NULL, &tupdesc)`** asks for it *at runtime*
rather than hardcoding it. The function was declared with `OUT idx int, OUT val
text`, so the server already knows the row shape and can compute the descriptor
from the `pg_proc` entry of this particular call. Asking at runtime is what
allows one C symbol to serve several declarations, or a polymorphic signature
whose real types are only known per call site. The return value is checked
against `TYPEFUNC_COMPOSITE`, because the same call can legitimately report that
the context cannot accept a record at all.

**`BlessTupleDesc(tupdesc)`** registers the anonymous row type in the backend's
type cache and stamps it with a typmod, so anything downstream that receives one
of these tuples can look its shape back up. Skip it and the descriptor is a local
struct that nothing else can resolve; the symptom is `record type has not been
registered` at execution time, not at build time.

**`heap_form_tuple(tupdesc, values, nulls)`** packs the parallel `Datum` and
`bool` arrays into the physical tuple layout — null bitmap, alignment padding,
varlena payloads inline — that the rest of the executor expects. The `nulls[]`
array is not optional: `heap_form_tuple` reads it to build the bitmap, so leaving
it uninitialized produces columns that are randomly NULL. `HeapTupleGetDatum`
then wraps the result so it can be returned as a single `Datum`.

That tuple is allocated in the per-tuple context, and that is correct — unlike
the per-set state, a tuple only has to survive until the caller consumes it.

## 6. Materialize mode

The second implementation is short enough to read in one go:

```c
InitMaterializedSRF(fcinfo, 0);
st = split_text(PG_GETARG_TEXT_PP(0), PG_GETARG_TEXT_PP(1));
for (i = 0; i < st->nfields; i++)
{
    fill_row(i + 1, st->fields[i], values, nulls);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}
PG_RETURN_NULL();
```

**`InitMaterializedSRF` (PostgreSQL 15+)** replaced about twenty lines of
boilerplate that every materialize-mode extension used to copy from the last one:
verify `rsinfo` is non-NULL and is really a `ReturnSetInfo`, check
`allowedModes`, resolve the result `TupleDesc`, switch into the per-query context,
create the tuplestore, switch back, and store the tuplestore and descriptor into
`rsinfo->setResult` / `rsinfo->setDesc`. Older extension code in the wild still
does all of it by hand — recognize the pattern when you meet it.

**`rsinfo->allowedModes`** is a bitmask by which the *caller* declares which
protocols it can handle: `SFRM_ValuePerCall`, `SFRM_Materialize`, and the
auxiliary `SFRM_Materialize_Random` (the caller needs to rescan, so the
tuplestore must be built with random access) and `SFRM_Materialize_Preferred`.
The check matters because not every context accepts both, and the failure is
`set-valued function called in context that cannot accept a set`.
`InitMaterializedSRF` performs the check for you and raises properly if the mode
is not allowed.

**A tuplestore is not automatically in memory.** It buffers up to `work_mem` and
then spills to a temporary file, transparently. So materialize mode does not risk
an out-of-memory kill on a big set — it risks writing your entire result to disk
and reading it back, plus the latency of producing the *last* row before the
caller sees the *first*. That is the real cost, and it is why value-per-call
exists.

Note the return: materialize mode returns no value at all. `PG_RETURN_NULL()` is
the convention; the rows already live in `rsinfo->setResult`.

## 7. Using SRFs from SQL

The idiomatic place for a set-returning function is the `FROM` clause, where it
becomes a **`Function Scan`** and behaves like any other relation — it can be
joined, filtered and ordered:

```sql
EXPLAIN (VERBOSE, COSTS OFF) SELECT * FROM de_split_line('a|b|c', '|');
```
```
 Function Scan on public.de_split_line
   Output: idx, val
   Function Call: de_split_line('a|b|c'::text, '|'::text)
```

**`LATERAL`** is what lets that function reference columns from a table to its
left, which is the form you actually want when exploding a column across rows —
see the query in section 1. (For a bare function call in `FROM`, PostgreSQL
implies `LATERAL` for you; writing it is documentation.)

An SRF may also appear in the **target list**, and this is where history matters.
Before PostgreSQL 10, multiple set-returning functions in one `SELECT` list
produced rows equal to the *least common multiple* of their row counts — a
genuinely surprising rule that silently generated wrong answers. Since
PostgreSQL 10 the planner instead inserts a dedicated **`ProjectSet`** node,
which expands the SRFs in lockstep and pads the shorter one with NULLs:

```sql
EXPLAIN (VERBOSE, COSTS OFF) SELECT de_split_line('a|b|c', '|');
```
```
 ProjectSet
   Output: de_split_line('a|b|c'::text, '|'::text)
   ->  Result
```

Either way, prefer the `FROM` clause. It expresses the intent, exposes the
columns by name instead of as an anonymous composite, and gives the planner a
relation it can reason about.

**But there is a catch that section 4's "the caller can stop early" glosses
over, and it is the most useful thing in this lesson.** The two nodes consume a
value-per-call SRF differently:

- **`ProjectSet`** calls your function lazily, one row at a time, and really does
  stop early.
- **`Function Scan`** calls `ExecMakeTableFunctionResult`, which drains your
  function to completion into a **tuplestore** before returning the first row —
  even though you implemented the streaming protocol.

You can prove it with a built-in value-per-call SRF and no C at all:

```sql
SET statement_timeout = '8s';
SELECT * FROM generate_series(1, 200000000) LIMIT 1;  -- FROM  → Function Scan
SELECT generate_series(1, 200000000) LIMIT 1;         -- list → ProjectSet
```
```
ERROR:  canceling statement due to statement timeout
Time: 8254.467 ms

 generate_series
-----------------
               1
Time: 0.134 ms
```

Same function, same `LIMIT 1`; one materializes two hundred million rows and one
returns immediately. So value-per-call buys you flat memory *inside your
function* unconditionally, but it only buys the caller an early exit when the
caller is a node that streams. Do not assume a `LIMIT` in the `FROM` clause makes
an expensive SRF cheap — measure it.

## 8. Using this for real

A pipe-delimited export from an upstream system, landed as raw text and turned
into a typed table in one statement. The lines below are the ones that actually
show up: one a field short, one with junk trailing columns, one with an empty
field.

```sql
CREATE EXTENSION de_split;

CREATE TABLE raw_import(lineno serial, line text);
INSERT INTO raw_import(line) VALUES
 ('1001|Café Ltd|2026-01-04|1499.50'),
 ('1002|Bäcker GmbH|2026-01-05|82.00'),
 ('1003|Nordic A/S|2026-01-05'),
 ('1004|Delta Co|2026-01-06|17.25|EUR|ignored'),
 ('1005||2026-01-07|0.00');
```

Profile the raggedness before loading anything — this is the query that tells
you what you are dealing with:

```sql
SELECT r.lineno, count(*) AS fields, max(length(s.val)) AS max_field_len
FROM raw_import r, LATERAL de_split_line(r.line, '|') s
GROUP BY r.lineno ORDER BY r.lineno;
```
```
 lineno | fields | max_field_len
--------+--------+---------------
      1 |      4 |            10
      2 |      4 |            11
      3 |      3 |            10
      4 |      6 |            10
      5 |      4 |            10
```

Now pivot `(idx, val)` rows back into columns. `max(val) FILTER (WHERE idx = n)`
is the pivot; a missing field simply produces no row, so the aggregate yields
NULL instead of failing:

```sql
CREATE TABLE orders(order_id int, customer text, ordered_on date, amount numeric);

INSERT INTO orders
SELECT max(val) FILTER (WHERE idx = 1)::int,
       nullif(max(val) FILTER (WHERE idx = 2), ''),
       max(val) FILTER (WHERE idx = 3)::date,
       max(val) FILTER (WHERE idx = 4)::numeric
FROM raw_import r, LATERAL de_split_line(r.line, '|') s
GROUP BY r.lineno;

SELECT * FROM orders ORDER BY order_id;
```
```
 order_id |  customer   | ordered_on | amount
----------+-------------+------------+---------
     1001 | Café Ltd    | 2026-01-04 | 1499.50
     1002 | Bäcker GmbH | 2026-01-05 |   82.00
     1003 | Nordic A/S  | 2026-01-05 |
     1004 | Delta Co    | 2026-01-06 |   17.25
     1005 |             | 2026-01-07 |    0.00
```

All five rows, the short one NULL in `amount`, the extra columns on 1004 dropped
because nothing selects `idx = 5`.

### Where `COPY` is the better tool — and where it is not

`COPY` is the right answer for clean data and it is not close. Same 200 000-line
file, PostgreSQL 17:

| | Time |
|---|---|
| `COPY` straight into the typed table, `FORMAT csv, DELIMITER '\|'` | **220 ms** |
| `COPY` into a one-column staging table (189 ms) + the `LATERAL` pivot (1569 ms) | **1758 ms** |

**8x slower**, for byte-identical results (verified: 200 000 rows join exactly).
`COPY` writes tuples straight into the heap; the pivot reads text, splits it,
groups it and re-inserts.

What buys the 8x back is the file above. Point `COPY` at those five lines:

```sql
CREATE TEMP TABLE copy_target(order_id int, customer text, ordered_on date, amount numeric);
COPY copy_target FROM stdin WITH (FORMAT csv, DELIMITER '|');
1001|Café Ltd|2026-01-04|1499.50
1002|Bäcker GmbH|2026-01-05|82.00
1003|Nordic A/S|2026-01-05
1004|Delta Co|2026-01-06|17.25|EUR|ignored
1005||2026-01-07|0.00
\.
SELECT count(*) FROM copy_target;
```
```
ERROR:  missing data for column "amount"
CONTEXT:  COPY copy_target, line 3: "1003|Nordic A/S|2026-01-05"
 count
-------
     0
```

**Zero rows loaded** — one ragged line aborts the entire load. PostgreSQL 17's
`ON_ERROR ignore` does not help here either; it covers *data type conversion*
failures only, so a `NOT_A_NUMBER` in the amount column is skipped with a notice,
but a row with the wrong number of fields still kills the transaction. Both
behaviours are verified above.

So the rule is: `COPY` for well-formed data, staging table plus SRF when the
lines are ragged or dirty enough that you need to inspect them *as data* before
committing to a shape. The 1.5 s is what you pay to never be told "0 rows" at
3 a.m.

Cleanup:

```sql
DROP TABLE orders; DROP TABLE raw_import; DROP EXTENSION de_split;
```

## 9. Exercises

**(a) Add a `max_fields` argument that refuses to explode further.**
Declare a three-argument overload `de_split_line(line text, delim text,
max_fields int, OUT idx int, OUT val text)` in a new
`sql/de_split--1.0--1.1.sql` upgrade script plus a matching full-install
`--1.1.sql`, list both in `DATA`, and bump `default_version` in the `.control`
file. In C, raise when the count is exceeded:

```c
ereport(ERROR,
        (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
         errmsg("line has more than %d fields", max_fields)));
```

Two things to notice. First, you can raise from inside the first-call branch
while `multi_call_memory_ctx` is the current context and leak nothing — the abort
path deletes it. Second, `pg_regress` diffs the `ERROR:` line like any other
output, so add the failing call to `test/sql/de_split.sql` and the raised error
becomes a genuine assertion.

**(b) Teach `de_split_line` a quote character.**
A delimiter inside `"..."` should not split: `a,"b,c",d` is three fields, not
four. Handle a doubled quote (`""`) as a literal quote inside a quoted field,
CSV-style. This turns `split_text` from a `memcmp` loop into a small state
machine, and it is worth doing precisely because it forces the question of what
happens to the per-set state when input is malformed — an unterminated quote
should `ereport`, not read past the end of the varlena. Remember the input is a
varlena with an explicit length and **no NUL terminator**: every loop bound comes
from `VARSIZE_ANY_EXHDR`, never from `strlen`.

**(c) Compare the plans.**

```sql
EXPLAIN (VERBOSE, COSTS OFF) SELECT * FROM de_split_line('a|b|c', '|');
EXPLAIN (VERBOSE, COSTS OFF) SELECT * FROM de_split_line_mat('a|b|c', '|');
EXPLAIN (VERBOSE, COSTS OFF) SELECT de_split_line('a|b|c', '|');
EXPLAIN (VERBOSE, COSTS OFF) SELECT de_split_line_mat('a|b|c', '|');
```

The first two are `Function Scan`, the last two are `ProjectSet` over `Result`.
The lesson is what does *not* differ: the plan is identical for both
implementations. The value-per-call/materialize choice is invisible to the
planner — it is a property of the C protocol, not of the SQL contract, which is
why you can swap one for the other without breaking a single query.

Then find where the two protocols genuinely diverge — which, per section 7, is
*not* under a `Function Scan`. Reproduce the `generate_series` timing experiment
from section 7 and answer for yourself: given that `Function Scan` drains a
value-per-call SRF into a tuplestore anyway, what is left that value-per-call
still buys you? (Two things: your own function's peak memory stays flat instead
of holding every field at once, and a `ProjectSet` caller can stop early.)
