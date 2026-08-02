# Lesson 05 — A Custom Type and Its Operator Class

`semver`: a twelve-byte `major.minor.patch` type that sorts numerically, groups
by equality, and — the point of the whole lesson — can be the key of a btree
index, so `WHERE v > '1.0.0'` gets an **Index Scan** instead of a table scan.

Every previous lesson added a *function*. This one adds a *type*, which is a
different kind of thing: functions are leaves the planner calls, a type is a
vocabulary the planner reasons about. Teaching PostgreSQL what a version *is*
takes two functions; teaching it what a version can *do* takes an operator
class.

## 1. The problem

Versions get stored as `text` because `text` is where everything starts. It
works until the first `ORDER BY`:

```sql
SELECT '1.10.0' > '1.9.0';   -- f
```

`f`. As text, `1.10.0` comes *before* `1.9.0`, because `'1'` sorts before `'9'`
and the comparison stops there. Every version-aware question you can ask of that
column is now quietly wrong:

| Question | `text` answers | Truth |
|---|---|---|
| Latest release? | `9.99.9` | `11.99.9` |
| Releases in the `1.9.0`–`1.20.0` window? | **0 rows** | **2 725 rows** |
| `ORDER BY v` | `1.10.0` before `1.9.0` | `1.9.0` before `1.10.0` |

Those are measured, not illustrative — section 9 builds the table they came
from. The failure mode is the dangerous one: no error, no warning, an empty
result set that looks like "no releases in that window" and is actually "your
comparison operator does not understand your data".

The usual workaround is to parse in every query:

```sql
WHERE string_to_array(v, '.')::int[] > ARRAY[1,9,0]
```

That is correct, and it is a tax you pay in every query forever, in every
application, in every ad-hoc `psql` session by every colleague who does not know
the rule. The alternative is to teach the database what a version is **once**.

## 2. Run it

```bash
make lesson N=05
```

Expected: `All 1 tests passed.`

## 3. The diagram

![Type and opclass](type-and-opclass.svg)

## 4. What a type is

A type in PostgreSQL is a much smaller thing than the word suggests. Strip it
down and it is:

- a **binary representation** — for us, `struct Semver { int32 major, minor, patch; }`
- an **input function**, `cstring → semver`
- an **output function**, `semver → cstring`
- a **storage description** the tuple deformer uses to find the next column

Nothing else is mandatory. Everything else — comparison, indexing, casts, binary
send/recv, aggregation — is bolted on afterwards, and if you never bolt it on
the type simply cannot do those things.

### The shell type

`semver_in` must return `semver`, but `semver` cannot be created without
`semver_in`. `CREATE TYPE semver;` with no body breaks the cycle: it reserves the
name as a **shell type**, an entry in `pg_type` with no I/O functions and no
size, which exists only so the two function declarations have something to name.
The second `CREATE TYPE semver (...)` fills the shell in.

Is the explicit `CREATE TYPE semver;` actually required? Measured, on this
server: **no.** Delete the line and the script still runs, because
`CREATE FUNCTION` creates the shell for you and says so:

```
NOTICE:  type "semver" is not yet defined
DETAIL:  Creating a shell type definition.
NOTICE:  argument type semver is only a shell
```

Two notices telling you the database just made a decision on your behalf. Write
the line anyway. It converts an implicit side effect into a declaration a reader
can see, it keeps the extension script's meaning independent of whether a future
PostgreSQL keeps that convenience, and it puts the explanation of the cycle at
the top of the file where someone will read it.

### The storage description

```sql
INTERNALLENGTH = 12,        -- three int32s
ALIGNMENT      = int4,
STORAGE        = plain
```

- **`INTERNALLENGTH = 12`** must equal `sizeof(Semver)`. This is the number the
  tuple deformer adds to a pointer to find the *next* column, so getting it
  wrong does not corrupt the `semver` column — it corrupts every column after it
  in the row. It fails silently, at read time, long after the write.

  We do not trust ourselves to keep those two numbers in sync by hand:

  ```c
  StaticAssertDecl(sizeof(Semver) == 12,
                   "sizeof(Semver) must match INTERNALLENGTH = 12 in de_semver--1.0.sql");
  ```

  Add a field, change a width, and the build stops. This is the cheapest
  possible insurance against the most expensive possible bug in this file.

- **`ALIGNMENT = int4`** must match the struct's strictest member. Our members
  are all `int32`, so `int4`. If the struct held an `int64` or a `double` you
  would need `double`, and the `INTERNALLENGTH` would grow to include the
  padding the compiler inserts.

- **`STORAGE = plain`** — a fixed-length type is never compressed and never
  TOASTed. That is not an optimisation choice, it is the only legal value:
  TOAST needs a varlena header to record the out-of-line pointer, and we do not
  have one.

### Pass by value vs pass by reference

An 8-byte-or-smaller type can be `PASSEDBYVALUE`: the value is carried *in* the
`Datum` register and no memory is allocated. Twelve bytes does not fit, so
`semver` is pass-by-reference and every function receives a pointer:

```c
#define PG_GETARG_SEMVER_P(n)   DatumGetSemverP(PG_GETARG_DATUM(n))
```

This is why `semver_in` must `palloc` its result. The value must outlive the
function call, and `palloc` puts it in the current memory context, which the
executor owns and will free at the right time. A `static` buffer or a stack
address would be a use-after-free that appears only under concurrency.

## 5. The input function is the trust boundary

`semver_in` is the only place the outside world enters the type. It is called
for every literal in every query, every field of every `COPY FROM`, every
parameter bound by every client driver. **Anything it accepts becomes bytes on
disk that every other function in this file must then survive.**

`semver_cmp` has no validation in it, and should not have: it dereferences three
`int32`s and compares them. It can only do that because `semver_in` guarantees
there is nothing else there. Push validation later than the input function and
you have to repeat it in ten places and you will miss one.

So the parser is strict on purpose. It rejects `1.2` (too few components),
`1.2.3.4` (trailing junk), `a.b.c` (not numeric), `-1.0.0` (a version component
is non-negative by definition — the leading `-` is not a valid start of a
component) and `''`. It also rejects values over `INT32_MAX` rather than
silently wrapping. Each rejection produces `ERROR:  invalid input syntax for
type semver: "..."` with a `DETAIL:` line saying which rule was broken; all five
are asserted in the test file.

### `in` and `out` must be exact inverses

`pg_dump` does not dump your bytes. It calls `semver_out` on every value and
writes the text; `pg_restore` feeds that text back through `semver_in`. If the
round trip is not the identity, **the data loss happens at restore time**, on
the day you can least afford it, in a file that already looked fine.

This is why `semver_out` is `psprintf("%d.%d.%d", ...)` and nothing cleverer. No
zero-padding, no `v` prefix, no locale-dependent formatting — anything
`semver_in` would not read back is a bug even if it renders nicely.

## 6. Operator classes

An access method — btree, hash, GiST, GIN, BRIN — knows nothing about your type.
It knows about a *contract*: "give me these operators and these support
functions and I will build an index". An **operator class** is a filled-in copy
of that contract.

btree's contract is five operators and one function:

| Strategy | Operator | Meaning to btree |
|---|---|---|
| 1 | `<` | less than |
| 2 | `<=` | less than or equal |
| 3 | `=` | equal |
| 4 | `>=` | greater than or equal |
| 5 | `>` | greater than |

| Support | Function | Used for |
|---|---|---|
| 1 | `semver_cmp(a, b) → int` | descending the tree, sorting, merge joins |

The strategy *numbers* are the interface, not the operator names. `1` means
"less than" to every btree index in the system; you could name your operator
`<<<` and btree would not care, because it looks up strategy 1 and calls
whatever is registered there. Our operators are named `<`…`>` for humans.

`DEFAULT FOR TYPE semver` means `CREATE INDEX ON releases (v)` finds this
opclass without being told. Without `DEFAULT` the index would have to be
declared `(v semver_ops)` every time.

### `semver_cmp` must agree with `=`

This is the one invariant that will hurt you if you break it. btree navigates
with `semver_cmp` but the executor rechecks with the `=` operator, so if
`semver_cmp` returns 0 for a pair that `semver_eq` calls false, **an index scan
and a sequential scan return different rows for the same query** — and which one
you get depends on the planner's mood that day.

Our file makes this structurally impossible: `semver_cmp_internal` is the only
comparison logic in the extension, and all seven SQL-visible comparison
functions are macro-generated wrappers over it.

```c
#define SEMVER_BOOL_OP(name, op) ... semver_cmp_internal(...) op 0 ...
SEMVER_BOOL_OP(semver_eq, ==)
```

One source of truth is not a style preference here. It is how you make the
invariant hold by construction instead of by vigilance.

### What the opclass does *not* buy you

The opclass gives you `ORDER BY`, `DISTINCT`, `GROUP BY`, merge joins and
`CREATE INDEX`. It does **not** give you `min()` and `max()`, and this surprises
almost everyone:

```
ERROR:  function max(semver) does not exist
```

`max` is not one polymorphic function. It is a *family* of per-type aggregates —
run `\da+ max` and count them — each with its own two-argument transition
function. A new type needs its own pair:

```sql
CREATE AGGREGATE max(semver) (
    SFUNC = semver_larger, STYPE = semver, COMBINEFUNC = semver_larger,
    SORTOP = >, PARALLEL = SAFE);
```

`SORTOP` is where the opclass pays off again. It tells the planner "this
aggregate is the last row of an `ORDER BY` using this operator" — and since that
operator is in our btree opclass, the index can answer `max(v)` outright:

```
 Result (actual rows=1 loops=1)
   InitPlan 1
     ->  Limit (actual rows=1 loops=1)
           ->  Index Only Scan Backward using releases_v_idx on releases (actual rows=1 loops=1)
                 Index Cond: (v IS NOT NULL)
 Execution Time: 0.027 ms
```

Twenty-seven microseconds over 300 000 rows, because it read exactly one index
entry. Without `SORTOP` that is a full aggregate over the whole table.

## 7. Why `COMMUTATOR`, `NEGATOR` and `RESTRICT` matter

The clauses on `CREATE OPERATOR` look like documentation. They are inputs to the
planner, and omitting them costs you plans.

### `COMMUTATOR` — expression rewriting

An index can only be used when the indexed column is on the **left** of the
operator. Write the constant first and, without a commutator, you get a
sequential scan. With one, the planner flips the expression:

```
 Bitmap Heap Scan on releases
   Recheck Cond: ('11.90.0'::semver < v)     <- what you wrote
   ->  Bitmap Index Scan on releases_v_idx
         Index Cond: (v > '11.90.0'::semver)  <- what it ran
```

`COMMUTATOR = >` on `<` is what licensed that rewrite. Note the operator also
*changed* — `<` became `>` — which is exactly what a commutator declaration
means: "swapping my arguments gives you this other operator".

### `NEGATOR` — `NOT` elimination

`NEGATOR = >=` on `<` lets the planner turn `NOT (v < x)` into `v >= x`, which
is indexable where `NOT (...)` is not.

### `RESTRICT` / `JOIN` — selectivity

These name the functions that estimate how many rows a comparison will return.
`scalarltsel`, `scalarlesel`, `scalargtsel`, `scalargesel` for the inequalities;
`eqsel`/`neqsel` for equality. They read the histogram `ANALYZE` built — and
because our type has a btree opclass, `ANALYZE` *can* build a histogram, since
it sorts the sample with `semver_cmp`. The three mechanisms are one mechanism.

```
 Bitmap Heap Scan on releases  (cost=36.03..2139.84 rows=1498 width=6) (actual rows=2475 loops=1)
   Recheck Cond: (v > '11.90.0'::semver)
   ->  Bitmap Index Scan on releases_v_idx  (cost=0.00..35.66 rows=1498 width=0) (actual rows=2475 loops=1)
```

Estimated 1 498, actual 2 475 — the right order of magnitude, which is all a
planner needs. Leave `RESTRICT` off and the estimate falls back to a fixed
guess of one third of the table: **100 000 rows** instead of 2 475. At that
estimate the planner abandons the index, and every join above this node is
planned against a number that is off by 40x.

`MERGES` on `=` is the same idea for joins: it declares that the operator is
mergejoinable, which it is precisely because it comes from a btree opclass.

### The test's own assertion

`test/sql/de_semver.sql` does not trust prose. It captures `EXPLAIN` output into
a temp table (an `EXPLAIN` cannot be a subquery) and asserts on it:

```sql
DO $$ ... FOR r IN EXPLAIN (COSTS OFF) SELECT note FROM releases WHERE v > '1.0.0'::semver
     LOOP INSERT INTO plan_lines VALUES (r."QUERY PLAN"); END LOOP; END $$;
SELECT count(*) > 0 AS ok FROM plan_lines WHERE l LIKE '%Index%Scan%';
```

If the opclass is ever mis-wired, that `ok` turns `f` and the lesson fails.

### One bug the test found in itself

```sql
SELECT v::text FROM releases ORDER BY v;   -- sorts as TEXT
```

A bare name in `ORDER BY` resolves to an **output column** before a table
column, and the output column here is `v::text`. That query sorts by text and
returns `0.1.0, 1.10.0, 1.9.0, 2.0.0` — the exact bug this type exists to
prevent, hiding inside the test written to prove the bug was fixed. The fix is
an alias:

```sql
SELECT v::text AS version FROM releases ORDER BY v;   -- sorts as SEMVER
```

Worth internalising: a correct type does not save you from a query that never
asked the type anything.

## 8. What we left out

**`send` and `recv`** — the binary wire protocol. `semver_out`/`semver_in` are
the *text* representation; `send`/`recv` are the binary one, used when a client
sets binary result format and by `COPY ... WITH (FORMAT binary)`. You need them
if you are moving hundreds of millions of values and the text conversion shows
up in a profile, and they must use `pq_sendint32`/`pq_getmsgint` so the bytes
are big-endian and portable between architectures.

**`typmod`** — the `(n)` in `varchar(10)`. A type modifier is an `int32` carried
in the column definition, parsed by a `typmod_in` function and applied by a
`typmod_out` plus a length-coercion cast. For `semver` there is nothing to
parameterise; you would want it for something like `money(currency)`.

**Casts to and from `text`** — we get `'1.2.3'::semver` for free because that is
the *literal* syntax calling `semver_in`, and `v::text` for free via the I/O
conversion cast PostgreSQL synthesises. An explicit `CREATE CAST (semver AS
text) WITH FUNCTION ... AS ASSIGNMENT` would let `semver` be assigned to a
`text` column without a cast, which is usually a mistake to allow.

**A hash operator class** — btree gives merge joins and sorting; hash joins and
`HashAggregate` need `hash` opclass support function 1, a `semver_hash(semver) →
int32`. Without it a `GROUP BY v` over many groups must sort rather than hash.
The rule is the mirror of the btree invariant: **equal values must hash equal**,
so `semver_hash` must be derived from exactly the fields `semver_eq` compares.

**Range and exclusion support** — with a btree opclass in hand, `CREATE TYPE
semverrange AS RANGE (SUBTYPE = semver)` is one statement, and gives you
`'[1.0.0,2.0.0)'::semverrange @> v` and GiST exclusion constraints.

## 9. Using this for real

A deployment tracker: which version of which service is running, and since when.
This is the table where a wrong `ORDER BY` becomes a wrong rollback.

```sql
CREATE EXTENSION de_semver;

CREATE TABLE releases    (v semver, service text, deployed_at timestamptz);
CREATE TABLE releases_txt(v text,   service text, deployed_at timestamptz);

-- 12 majors x 100 minors x 10 patches = 12 000 distinct versions, 25 services each.
INSERT INTO releases_txt
SELECT (i % 12) || '.' || ((i / 12) % 100) || '.' || ((i / 1200) % 10),
       'svc-' || (s % 25),
       TIMESTAMPTZ '2024-01-01' + (i || ' minutes')::interval
FROM generate_series(0, 11999) i, generate_series(1, 25) s;

INSERT INTO releases SELECT v::semver, service, deployed_at FROM releases_txt;

CREATE INDEX releases_v_idx     ON releases (v);
CREATE INDEX releases_txt_v_idx ON releases_txt (v);
ANALYZE releases; ANALYZE releases_txt;
```

300 000 rows. Heap 17 MB as `semver`, 15 MB as `text` — the type costs 2 MB
because 12 fixed bytes beats a short varlena only once versions get long. The
index is the other way: 9 280 kB versus 2 256 kB. **You are not doing this to
save space.** Ground truth is known by construction: the highest version present
is `11.99.9`, and exactly 2 725 rows fall in `(1.9.0, 1.20.0)`.

Collation is `en_US.utf8`, the default — none of what follows is a C-locale
artefact.

### (a) The wrong answers, as `text`

```sql
SELECT max(v) FROM releases_txt;
SELECT v FROM releases_txt WHERE service='svc-1' ORDER BY v DESC LIMIT 5;
SELECT count(*) FROM releases_txt WHERE v > '1.9.0' AND v < '1.20.0';
```
```
 max                     v                    count
--------            --------                 -------
 9.99.9              9.99.9                        0
                     9.99.8
                     9.99.7
                     9.99.6
                     9.99.5
```

Three failures, none of them an error:

1. **`max(v)` says `9.99.9`.** The real latest release is `11.99.9`. Every
   version `10.x.y` and `11.x.y` — 50 000 rows, a sixth of the table — is
   invisible to `max`, because `'1'` sorts before `'9'`. A "what is running in
   production" dashboard built on this is confidently a year out of date.
2. **`ORDER BY v DESC` agrees with it**, so the dashboard and the drill-down are
   consistent with each other and both wrong. There is no cross-check that fires.
3. **The range predicate returns 0 rows.** Not "a few rows", not "the wrong
   rows" — nothing. `1.10.0 > 1.9.0` is false as text, so the lower bound
   excludes the entire window it was meant to open. A release audit for that
   window reports "no releases", and it looks exactly like a true negative.

### (b) The same three queries, as `semver`

```sql
SELECT max(v)::text FROM releases;
SELECT v::text AS version FROM releases WHERE service='svc-1' ORDER BY v DESC LIMIT 5;
SELECT count(*) FROM releases WHERE v > '1.9.0'::semver AND v < '1.20.0'::semver;
```
```
 max                  version                 count
---------           ---------                -------
 11.99.9             11.99.9                    2725
                     11.99.8
                     11.99.7
                     11.99.6
                     11.99.5
```

Same SQL shape, same indexes, correct answers. Nothing in the *query* changed —
the column's type did.

### (c) The index really is used, on a user-defined type

Default settings; no `enable_seqscan = off`, no hints. The planner chose this
because `scalarltsel` and `scalargtsel` told it the predicate was selective:

```sql
EXPLAIN (ANALYZE, COSTS OFF, BUFFERS)
SELECT count(*) FROM releases WHERE v > '1.9.0'::semver AND v < '1.20.0'::semver;
```
```
 Aggregate (actual time=1.425..1.425 rows=1 loops=1)
   Buffers: shared hit=2738
   ->  Index Only Scan using releases_v_idx on releases (actual time=0.016..1.261 rows=2725 loops=1)
         Index Cond: ((v > '1.9.0'::semver) AND (v < '1.20.0'::semver))
         Heap Fetches: 2725
         Buffers: shared hit=2738
 Planning Time: 0.073 ms
 Execution Time: 1.441 ms
```

Wait — `Heap Fetches: 2725`, not 0. That is the whole scan visiting the heap
anyway, once per row, to ask whether each tuple is visible to us: 2 738 buffers
for 2 725 rows. **An index-only scan is only index-*only* where the visibility
map says a page is all-visible, and `ANALYZE` does not set the visibility map —
`VACUUM` does.** The setup above ran only `ANALYZE`, so nothing is marked.

```sql
VACUUM releases;
```

Same query, same plan shape, nothing else changed:

```
 Aggregate (actual time=0.532..0.533 rows=1 loops=1)
   Buffers: shared hit=14
   ->  Index Only Scan using releases_v_idx on releases (actual time=0.013..0.379 rows=2725 loops=1)
         Index Cond: ((v > '1.9.0'::semver) AND (v < '1.20.0'::semver))
         Heap Fetches: 0
         Buffers: shared hit=14
 Planning Time: 0.044 ms
 Execution Time: 0.545 ms
```

**14 buffers instead of 2 738, and zero heap fetches** — over a type that did not
exist when the server was compiled. Worth keeping: on a freshly loaded table the
index-only scan you were promised is a normal index scan wearing its name until
somebody vacuums.

### (d) The timings

Nine runs each, warm cache, `\timing on`, median reported. The `text` column is
made *correct* by parsing in the predicate, which is the honest comparison: an
answer that is wrong in 0 ms is not a baseline.

| Approach | Correct? | Plan | Median |
|---|---|---|---|
| `semver` + btree index | yes | Index Only Scan | **0.56 ms** |
| `text` + `string_to_array(v,'.')::int[]` | yes | Parallel Index Only Scan + Filter | **171.47 ms** |
| `text` + plain `v > '1.9.0'` | **no** (0 rows) | Index Only Scan | 0.25 ms |

**308x.** The parsed-text query is not slow because parsing is expensive; it is
slow because the parse is a function call the index cannot see through, so the
predicate becomes a `Filter` and all 300 000 rows are read to find 2 725. The
plan says so:

```
 ->  Parallel Index Only Scan using releases_txt_v_idx on releases_txt (actual time=24.262..163.349 rows=908 loops=3)
       Filter: (((string_to_array(v, '.'::text))::integer[] > '{1,9,0}'::integer[]) AND ...)
       Rows Removed by Filter: 99092
 Execution Time: 169.804 ms
```

Two parallel workers, and it still loses by two orders of magnitude.

### The fair objection: just index the expression

```sql
CREATE INDEX releases_txt_parsed_idx ON releases_txt ((string_to_array(v,'.')::int[]));
```

This is the right thing to say, and it mostly works:

| | Median | Index size |
|---|---|---|
| `semver` + btree | **0.56 ms** | 9 280 kB |
| `text` + expression index | 1.45 ms | 17 MB |

2.6x slower and nearly twice the index, but the same order of magnitude — if
throughput were the only argument, the expression index would be a defensible
answer. It is not the only argument, because **the expression index does not fix
the type**:

```sql
SELECT max(v) FROM releases_txt;                                  -- 9.99.9   (still wrong)
SELECT count(*) FROM releases_txt WHERE v > '1.9.0' AND v < '1.20.0';  -- 0    (still wrong)
```

The index only helps a query that spells the parse out in full, character for
character, or the planner will not match it. Every `ORDER BY v`, every `max(v)`,
every `WHERE v > ...`, every join on `v`, from every application and every
colleague, is still silently wrong unless that person knew to write the parse.
You have not fixed the data model; you have added a fast path that only the
initiated can find.

With `semver`, the naive query *is* the correct query, and it is also the fast
one. That is what a type buys you, and it is not really about speed.

### What this costs you

Honesty about the other side:

- The `.so` must be rebuilt for every PostgreSQL major version and installed on
  every server, which means **no managed cloud** (RDS, Cloud SQL) unless the
  provider allowlists it. This is the single most common reason a project cannot
  use a custom type.
- `relocatable = false`: the extension lives in the schema it was installed
  into, forever. `ALTER EXTENSION ... SET SCHEMA` will refuse.
- Every client library sees `semver` as an unknown OID and falls back to text.
  ORMs will need a type handler.
- `DROP EXTENSION` fails while any column anywhere uses the type — which is
  correct behaviour and still an upgrade-day surprise.

For a versions column in a database you control, this trade is worth it. For a
column in someone else's managed Postgres, `text` plus a parsing view may be all
you can have — and now you know exactly what you are giving up.

## 10. Exercises

**(a) Add a hash operator class.** Write `semver_hash(semver) → int32` (combine
the three fields; `hash_any` over the 12 bytes is the shortcut, but think about
why that is safe here and not for a varlena type), register it as support
function 1 of a `hash` opclass, and confirm with `EXPLAIN` that a join of
`releases` to itself on `v` switches from a Merge Join to a Hash Join. Then
break it deliberately: make `semver_hash` ignore `patch` and watch equal values
land in different buckets and disappear from the join result. That is the hash
invariant failing, and it is the exact mirror of the `semver_cmp`/`=` invariant
in section 6.

**(b) Support prerelease tags.** `1.0.0-rc1 < 1.0.0` per the semver spec — a
prerelease sorts *before* its release, which means "absent" must compare as
*greater than* "present". The struct stops being fixed-length the moment you
store the tag, so this is really an exercise in converting to a varlena type:
`INTERNALLENGTH = VARIABLE`, `STORAGE = extended`, `SET_VARSIZE`, and
`#include "varatt.h"`. Note what does *not* change: `semver_cmp_internal` grows
one clause and every operator, the opclass, and both aggregates follow along for
free.

**(c) Add `send` and `recv`.** Implement `semver_send`/`semver_recv` with
`pq_sendint32`/`pq_getmsgint`, add `SEND = ` and `RECEIVE = ` to `CREATE TYPE`,
and verify with `COPY releases TO '/tmp/r.bin' WITH (FORMAT binary)` followed by
a `COPY ... FROM` round trip. Then confirm the bytes are big-endian by dumping
the file — that is the portability guarantee `pq_sendint32` exists to provide,
and it is why you cannot just `memcpy` the struct onto the wire.
