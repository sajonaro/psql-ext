# Lesson 04 — Approximate Distinct Count

`de_approx_distinct(anyelement) → bigint`: a HyperLogLog sketch that estimates
the number of distinct values in **a fixed 4 KB**, no matter how many distinct
values there are.

Lesson 03 ended on a cliffhanger: an aggregate with `STYPE = internal` will not
parallelize, because the transition state is a pointer and a pointer means
nothing in another process. This lesson resolves it. Adding `SERIALFUNC` and
`DESERIALFUNC` is the whole difference between

```
 Aggregate                         <- Lesson 03: everything merged in the leader
```

and

```
 Finalize Aggregate                <- Lesson 04: workers aggregate for real
```

## 1. The problem

`COUNT(DISTINCT user_id)` has no cheap plan. PostgreSQL must either sort the
whole column or build a hash table with one entry per distinct value. On a
6-million-row event table with 1.55 million distinct users, the plan is this:

```
 Aggregate
   ->  Sort
         Sort Key: user_id
         Sort Method: external merge  Disk: 70552kB
         ->  Seq Scan on events
```

Seventy megabytes spilled to disk, and a plain `Aggregate` — `COUNT(DISTINCT)`
is not parallelizable either. Section 9 has the measured timings; the short
version is 2.3 s versus 0.34 s.

The cost is not really the CPU, it is that **the memory is proportional to the
answer**. Ten million distinct users means a ten-million-entry hash table, per
group, all live at once if you add a `GROUP BY`.

**When approximation is the right answer:** dashboards, capacity planning,
anomaly detection, "how many unique visitors did we have", A/B test sizing,
anything where you would round the number before showing it to a human anyway.

**When it is not:** billing, compliance reporting, financial reconciliation,
deduplication counts you will act on per-row, or any number someone will audit.
A 1.6% expected error on an invoice is a lawsuit. Know which one you are in
before you reach for this.

## 2. Run it

```bash
make lesson N=04
```

Expected: `All 1 tests passed.`

That compiles `src/de_hll.c` in the container, installs `de_hll.so` and the SQL
script into the running server, then runs `test/sql/de_hll.sql` through
`pg_regress`, diffing byte-for-byte against `test/expected/de_hll.out`.

## 3. The diagram

![HLL flow](hll-flow.svg)

## 4. How HyperLogLog works

**The intuition is about coincidences.** Hash a value to 32 uniformly random
bits. The chance the hash starts with one zero is 1/2; with two zeros, 1/4; with
`k` zeros, `2^-k`. So if you hash a stream of distinct values and the longest run
of leading zeros you ever saw was 10, you have witnessed a 1-in-1024 coincidence
— which is weak but real evidence that you saw roughly 1024 distinct values.

Note what that estimator ignores: **duplicates**. Hashing the same value twice
produces the same bit pattern and cannot extend the longest run. That is the
whole reason this counts *distinct* values rather than rows, and it is why the
sketch needs no memory of what it has already seen.

One such observation is far too noisy to use — the estimate can only ever be a
power of two, and one unlucky hash throws it off by 4x. So HLL takes **4096
independent observations at once**: the top 12 bits of the hash select a
register, and the remaining 20 bits supply that register's leading-zero count.

```c
index     = hash >> (32 - HLL_PRECISION);   /* which register  */
remainder = hash << HLL_PRECISION;          /* the evidence    */
```

Each register keeps the **maximum** `rho` it has ever been shown. Averaging 4096
noisy estimates cuts the error by `sqrt(4096) = 64`, which is exactly where the
`1.04/sqrt(m)` accuracy formula comes from.

**Why harmonic, not arithmetic.** The per-register estimate is `2^rho`, an
exponential quantity, so a single unlucky register with a large `rho` would
dominate an arithmetic mean. The harmonic mean is driven by the *small* terms and
so is robust to exactly that outlier:

```c
sum      = Σ 1 / 2^registers[i];
estimate = alpha_m * m * m / sum;
```

**Why the small-range correction exists.** The harmonic estimator assumes every
register has seen something. When far fewer than `m` distinct values have gone
in, most registers are still zero, they each contribute `1/2^0 = 1` to `sum`, and
the formula collapses. Feed 100 distinct values to this sketch and the raw
estimator returns **3002** — off by 30x.

But empty registers are not noise, they are *exact information*: if `V` of `m`
registers are still empty, then by the balls-into-bins argument the count is
`m * ln(m/V)`. That is linear counting, and it is near-exact in the range where
HLL is worst:

```c
if (estimate <= 2.5 * m && zeros > 0)
    estimate = m * log(m / (double) zeros);
```

With 100 distinct integers, 98 registers are occupied, so
`4096 * ln(4096/3998) = 99.19 → 99`. **That 99 is the correct output, not a bug.**
Two of the hundred inputs hashed into the same register and the sketch genuinely
cannot tell them apart — which is why `test/sql/de_hll.sql` asserts a bound
rather than exact equality. An approximate algorithm should never have an exact
assertion pointed at it; the moment you write one, you are testing your hash
function's luck.

The original paper is Flajolet, Fusy, Gandouet & Meunier, *HyperLogLog: the
analysis of a near-optimal cardinality estimation algorithm* (2007).

## 5. Bounded state

Lesson 03's `ProfileState` held a `char *` array and `pstrdup`'d every sample
into the aggregate context — 72 bytes at 5 samples, and growing with the data.
This state does not grow:

```c
typedef struct HllState
{
    uint8   registers[HLL_REGISTERS];
} HllState;
```

That is the entire struct. `sizeof(HllState)` is 4096 bytes for one distinct
value and 4096 bytes for a billion.

| `p` | registers `m` | state size | expected error `1.04/√m` |
|---|---|---|---|
| 10 | 1 024 | 1 KB | 3.25 % |
| 12 | 4 096 | **4 KB** | **1.63 %** |
| 14 | 16 384 | 16 KB | 0.81 % |

Precision costs memory linearly and buys accuracy only as a square root — going
from 4 KB to 16 KB merely halves the error. 12 is the usual default because it
is where that trade stops being worth it.

Bounded state matters most where you would least expect it: a `HashAggregate`
holds **one live state per group**. `GROUP BY day` over a year is 365 states —
1.5 MB here, flat and predictable, versus a `COUNT(DISTINCT)` hash table per day
sized by that day's traffic.

`palloc0`, not `palloc`, is load-bearing. An unset register must read as 0
meaning "never hit"; garbage there would both corrupt the harmonic sum and
destroy the zero-count that linear counting depends on.

## 6. The parallel unlock

Everything in Lesson 03 looked ready for parallelism and none of it was enough.
Here is the same setup, with the same GUCs, in this lesson:

```sql
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;

EXPLAIN (COSTS OFF) SELECT de_approx_distinct(user_id) FROM events;
```

**Lesson 03 (`de_profile`, no serial functions):**

```
 Aggregate
   ->  Gather
         Workers Planned: 2
         ->  Parallel Seq Scan on big
```

**Lesson 04 (`de_hll`, with them):**

```
 Finalize Aggregate
   ->  Gather
         Workers Planned: 2
         ->  Partial Aggregate
               ->  Parallel Seq Scan on events
```

`Partial Aggregate` *below* the `Gather` is the thing to look for. It means each
worker builds its own sketch over its own slice of the table, and only 4 KB per
worker crosses the process boundary — instead of every row being shipped to the
leader to be aggregated single-threaded.

The two functions that bought it are pure mechanism:

| | |
|---|---|
| `SERIALFUNC` | `internal → bytea` — flatten a partial state for transport |
| `DESERIALFUNC` | `bytea, internal → internal` — rebuild it in the leader |

Because our state is already a flat byte array, both are a `memcpy`:

```c
result = (bytea *) palloc(VARHDRSZ + sizeof(HllState));
SET_VARSIZE(result, VARHDRSZ + sizeof(HllState));
memcpy(VARDATA(result), st, sizeof(HllState));
```

That is not an accident of the algorithm — it is why HLL was chosen for this
lesson. A state holding pointers (Lesson 03's sample list) would need a real
encoding on the way out and a real decoder on the way back.

Three details that bite:

- **`#include "varatt.h"`.** On PostgreSQL 16+, `SET_VARSIZE`, `VARDATA` and
  `VARSIZE_ANY_EXHDR` are no longer reachable through `postgres.h`. Omit it and
  gcc only *warns* about implicit declarations, then links a `.so` that
  misbehaves at runtime. Treat that warning as an error.
- **`de_hll_deserial` must allocate in the aggregate context**, which is why it
  goes through `hll_state_new` rather than a bare `palloc`. The state it returns
  outlives the function call — this is Lesson 03's memory-context trap, wearing
  a different hat.
- **The second `internal` argument to the deserial function is a dummy.** It is
  never read. It exists so the function's signature contains `internal`, which
  makes it uncallable from SQL — no user can construct a value of that type.
  Without it, `de_hll_deserial('...'::bytea)` would be a public API for handing
  arbitrary bytes to your C code.

## 7. Why `max` makes this easy

`COMBINEFUNC` is eleven lines:

```c
for (i = 0; i < HLL_REGISTERS; i++)
    if (s2->registers[i] > s1->registers[i])
        s1->registers[i] = s2->registers[i];
```

Merging two sketches is a pointwise maximum, and **that is the entire proof that
this aggregate parallelizes correctly.** `COMBINEFUNC` is required to produce the
same answer regardless of how rows were divided among workers or what order the
partial results came back in. Max satisfies that for free:

- **associative** — `max(max(a,b),c) = max(a,max(b,c))`, so any grouping of the
  rows gives the same registers.
- **commutative** — `max(a,b) = max(b,a)`, so the order partials arrive in is
  irrelevant. You do not control that order; the leader drains whichever worker
  is ready.
- **idempotent** — `max(a,a) = a`, so a value counted twice changes nothing.
  This is the same property that makes duplicates free in the transition
  function.

Together those make the register array a *join-semilattice*, and every
semilattice aggregate parallelizes trivially. It is worth recognising the shape,
because it tells you in advance which aggregates will be easy: `min`, `max`,
`sum`, `count`, `bool_and`, bloom filters and HLL all have it. `avg` does not
directly — which is why its state is a `(sum, count)` pair that *does*.

The payoff is measurable and exact. Over a table whose ids are physically
ordered, so each worker gets a disjoint id range:

```
 Finalize Aggregate (actual rows=1 loops=1)
   ->  Gather (actual rows=3 loops=1)
         Workers Planned: 2
         Workers Launched: 2
         ->  Partial Aggregate (actual rows=1 loops=3)
               ->  Parallel Seq Scan on ordered_events (actual rows=10000 loops=3)
```

Three partial sketches, each built from a different 10 000 ids. The merged
answer is `29390`. Running the identical query with
`max_parallel_workers_per_gather = 0` also gives `29390` — **bit-for-bit
identical**, not merely close. That equality is the semilattice property being
demonstrated rather than asserted: max-merging disjoint partitions is not an
approximation of the single-pass sketch, it *is* the single-pass sketch.

(Lesson 03's `COMBINEFUNC` was written, correct, and dead code — nothing could
reach it. This is where it wakes up.)

## 8. Using this for real

Daily unique-visitor rollups: the canonical use, and the one where the cost
difference stops being academic.

Build 30 days of traffic — 200 000 events a day, 6 million rows. The ids are
laid out so ground truth is exactly known: day `d` covers ids
`[d*50000+1, d*50000+100000]`, so **every day has exactly 100 000 distinct
users**, consecutive days overlap by half, and the 30-day union is exactly
`[1, 1550000]` — **1 550 000 distinct users**.

```sql
CREATE EXTENSION de_hll;

CREATE TABLE events(day date, user_id int);

INSERT INTO events
SELECT DATE '2026-01-01' + d,
       d * 50000 + ((s - 1) % 100000) + 1
FROM generate_series(0, 29) d, generate_series(1, 200000) s;

ANALYZE events;
```
```
 total_rows |  heap
------------+--------
    6000000 | 207 MB
```

### The measured comparison

Both queries below ran with `\timing on` and **default** parallel settings — no
GUC forcing at all. The planner chose the parallel plan for `de_approx_distinct`
on its own merits.

```sql
\timing on
SELECT count(DISTINCT user_id) FROM events;
SELECT de_approx_distinct(user_id)  FROM events;
```

| | result | true value | error | time | plan |
|---|---|---|---|---|---|
| `count(DISTINCT user_id)` | 1 550 000 | 1 550 000 | 0 % | **2303 ms** | `Aggregate` → `Sort` (**70 MB to disk**) |
| `de_approx_distinct(user_id)` | 1 548 578 | 1 550 000 | **0.0917 %** | **343 ms** | `Finalize` → `Gather` → `Partial` |

**6.7x faster, 0.09 % wrong, and 70 MB that never touched the disk.** The exact
plans, verbatim:

```
 Aggregate (actual rows=1 loops=1)
   ->  Sort (actual rows=6000000 loops=1)
         Sort Key: user_id
         Sort Method: external merge  Disk: 70552kB
         ->  Seq Scan on events (actual rows=6000000 loops=1)
```
```
 Finalize Aggregate (actual rows=1 loops=1)
   ->  Gather (actual rows=3 loops=1)
         Workers Planned: 2
         Workers Launched: 2
         ->  Partial Aggregate (actual rows=1 loops=3)
               ->  Parallel Seq Scan on events (actual rows=2000000 loops=3)
```

Note that the error observed (0.09 %) is far *better* than the 1.6 % headline
figure. 1.6 % is a standard deviation, not a bound — individual runs scatter
around it, and this one was lucky. Do not design against the number you happened
to measure.

### The rollup table

```sql
CREATE TABLE daily_sketch(day date PRIMARY KEY, approx_users bigint, exact_users bigint);

INSERT INTO daily_sketch
SELECT day, de_approx_distinct(user_id), count(DISTINCT user_id)
FROM events GROUP BY day;
```
```
    day     | approx_users | exact_users
------------+--------------+-------------
 2026-01-01 |        99859 |      100000
 2026-01-02 |        98087 |      100000
 2026-01-03 |       101909 |      100000
 2026-01-04 |       101228 |      100000
 2026-01-05 |       100195 |      100000
```

Across all 30 days: **average error 1.154 %, worst day 2.903 %** — consistent
with a 1.6 % standard deviation, and a good illustration of why you quote the
error as a distribution rather than a bound.

### Be honest about what this rollup is not

That table stores **the per-day answer, not the per-day sketch** — and the
difference is the entire point of a rollup.

`daily_sketch` cannot answer "how many unique users did we have across the whole
month" from its own rows. Try it:

```sql
SELECT sum(approx_users) FROM daily_sketch;
```
```
 naive_sum_of_days | true_30day_distinct
-------------------+---------------------
           2995083 |             1550000
```

**93 % too high**, because a user active on ten days is counted ten times. Sums
of distinct counts are not distinct counts, and no amount of accuracy in the
per-day number fixes that. Answering the 30-day question means going back to the
6-million-row table (the 343 ms query above) — a full rescan every time the
window changes.

The whole promise of a sketch is that you would **merge the 30 stored sketches**
in microseconds instead, and get the union exactly as accurately as a single
pass. **With the aggregate as built in this lesson, you cannot.** `STYPE` is
`internal`: an opaque pointer with no input function, no output function, and no
on-disk representation. It cannot be a column type, so there is nothing to store.

Making that work means exposing the 4 KB register array as a real SQL type — a
`de_hll_sketch` with `CREATE TYPE`, an I/O pair, and a `de_hll_union` aggregate
over it. That is **exercise (b)**, and Lesson 05 teaches the `CREATE TYPE`
machinery it needs. Everything above is what is genuinely possible today; the
merge-across-days pattern is the thing you are being shown you cannot yet do.

## 9. Exercises

**(a) Make precision a runtime argument.**
`de_approx_distinct(anyelement, int)` where the second argument is `p`. This is
more invasive than it looks, and every part of the difficulty is instructive:
the state must carry its own `p` (so it becomes a header plus a
variable-length register array, not a fixed struct); `de_hll_trans` must read
`p` from argument 2 but only on the first call, and reject a later row that
asks for a different one; `de_hll_combine` must `ereport` on mismatched
precisions rather than silently merging registers that mean different things;
and the serialized bytea needs the same header, because `de_hll_deserial` can no
longer infer the size from `sizeof(HllState)`. Note also that `p` must be a
constant expression — use `get_fn_expr_arg_stable` to check.

**(b) Expose the state as a first-class SQL type.**
The one that makes section 8 work. Define a `de_hll_sketch` type over the 4 KB
array with `CREATE TYPE` plus input/output functions (Lesson 05 covers this),
change `FINALFUNC` to return the sketch instead of a `bigint`, and add both a
`de_hll_union(de_hll_sketch)` aggregate and a `de_hll_count(de_hll_sketch)`
scalar. Then `daily_sketch` can hold a real sketch per day and

```sql
SELECT de_hll_count(de_hll_union(sketch)) FROM daily_sketch
WHERE day BETWEEN '2026-01-01' AND '2026-01-30';
```

answers the 30-day question by merging 30 rows of 4 KB instead of rescanning 6
million. Compare its runtime against the 343 ms measured above. Watch out for
one subtlety: your output function must produce something the input function
reads back byte-identically, or `pg_dump`/restore silently corrupts sketches —
hex-encoded bytea is the easy answer.

**(c) Measure against `COUNT(DISTINCT)` on 10 million rows.**
Scale section 8's table up and plot both. The interesting variable is not row
count but **distinct** count: raise it until `COUNT(DISTINCT)` spills to disk
(watch `Sort Method: external merge` in `EXPLAIN (ANALYZE, BUFFERS)`) and note
that the HLL line stays flat at 4 KB while the exact line goes superlinear. Then
try `GROUP BY day` on both and compare peak memory — one state per group is
where bounded state really pays.
