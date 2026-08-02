CREATE EXTENSION de_hll;

-- Small cardinalities go through the linear-counting correction, which is
-- near-exact but not exact: with 4096 registers, two of these 100 integers hash
-- into the same register, so only 98 registers are occupied and linear counting
-- reports 4096*ln(4096/3998) = 99.19 -> 99. That is the correct answer for this
-- sketch, and no implementation of it can return 100.
--
-- The bound is still tight enough to have teeth. Delete the linear-counting
-- branch from de_hll_final and the raw harmonic-mean estimator returns 3002
-- for this input, which is the failure this assertion exists to catch.
SELECT de_approx_distinct(g) BETWEEN 98 AND 102 AS ok FROM generate_series(1, 100) g;

-- Duplicates must not inflate the estimate.
SELECT de_approx_distinct(g % 10) = 10 AS ok FROM generate_series(1, 10000) g;

-- Empty input.
SELECT de_approx_distinct(g) = 0 AS ok FROM generate_series(1, 0) g;

-- NULLs are not values and must not be counted.
SELECT de_approx_distinct(v) = 2 AS ok
FROM (VALUES ('a'),(NULL),('b'),(NULL)) t(v);

-- Large cardinality: assert a bounded error, never an exact number. With
-- precision 12 the expected relative error is ~1.6%; 5% is a safe test bound
-- that still fails loudly if the estimator is broken.
SELECT abs(de_approx_distinct(g)::numeric - 100000) / 100000 < 0.05 AS ok
FROM generate_series(1, 100000) g;

-- Works on text as well as integers.
SELECT abs(de_approx_distinct(md5(g::text))::numeric - 50000) / 50000 < 0.05 AS ok
FROM generate_series(1, 50000) g;

-- Serialize/deserialize round trip must preserve the estimate. Forcing a
-- parallel plan is what actually exercises that path.
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;

-- 200 000 distinct ids in physical order, NOT `g % 20000`. That matters: with
-- `g % 20000` every id appears ten times and is near-certainly present in every
-- worker's chunk, so a COMBINEFUNC that silently threw a partial state away
-- would still land inside any sane error bound. With one occurrence each, a
-- discarded partial removes ids that appear nowhere else and the estimate moves.
CREATE TABLE events(user_id int);
INSERT INTO events SELECT g FROM generate_series(1, 200000) g;
ANALYZE events;

-- THE assertion this whole lesson exists for: the planner now chooses a
-- partial aggregate, which it refused to do in Lesson 03.
CREATE TEMP TABLE plan_lines(l text);
DO $$
DECLARE r record;
BEGIN
    FOR r IN EXPLAIN (COSTS OFF) SELECT de_approx_distinct(user_id) FROM events LOOP
        INSERT INTO plan_lines VALUES (r."QUERY PLAN");
    END LOOP;
END $$;

SELECT count(*) > 0 AS ok FROM plan_lines WHERE l LIKE '%Partial Aggregate%';
SELECT count(*) > 0 AS ok FROM plan_lines WHERE l LIKE '%Finalize Aggregate%';

-- And the parallel result is still correct. The strong form of that claim is
-- not "within 5% of 200 000" -- it is "bit-for-bit what the serial plan
-- produces". HyperLogLog registers hold a per-hash maximum, so merging is
-- associative, commutative and idempotent: the partial/finalize split must give
-- exactly the same sketch as one pass. Any partial state that goes missing, or
-- any COMBINEFUNC that merges the wrong way, breaks this equality even when the
-- number it returns still looks plausible.
SET max_parallel_workers_per_gather = 0;
CREATE TEMP TABLE hll_serial AS SELECT de_approx_distinct(user_id) AS n FROM events;
SET max_parallel_workers_per_gather = 2;
CREATE TEMP TABLE hll_parallel AS SELECT de_approx_distinct(user_id) AS n FROM events;

SELECT (SELECT n FROM hll_parallel) = (SELECT n FROM hll_serial) AS ok;

-- ...and it is also in the right neighbourhood, which the equality alone would
-- not catch if both plans were wrong the same way.
SELECT abs(de_approx_distinct(user_id)::numeric - 200000) / 200000 < 0.05 AS ok
FROM events;

DROP TABLE events;
RESET ALL;

-- The hash must run under the collation of the EXPRESSION, not the type's
-- default. Under a case-insensitive, non-deterministic collation 'abc' and
-- 'ABC' are the same value, so a distinct-count aggregate that disagrees with
-- count(DISTINCT) is simply wrong. Passing typentry->typcollation instead of
-- PG_GET_COLLATION() made this return 3 where SQL said 2.
CREATE COLLATION de_hll_ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false);
CREATE TEMP TABLE cifold(v text COLLATE de_hll_ci);
INSERT INTO cifold VALUES ('abc'), ('ABC'), ('AbC'), ('xyz');
SELECT de_approx_distinct(v) = count(DISTINCT v) AS ok FROM cifold;
DROP TABLE cifold;
DROP COLLATION de_hll_ci;

DROP EXTENSION de_hll;
