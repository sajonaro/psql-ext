CREATE EXTENSION de_profile;

CREATE TEMP TABLE customers(id int, name text);
INSERT INTO customers VALUES
    (1, 'alice'), (2, 'bob'), (3, NULL), (4, 'alice'), (5, 'christopher');

-- Aggregate ORDER BY makes the sample list deterministic, which is what lets
-- us assert on exact output rather than "some five values".
SELECT de_profile(name ORDER BY name) AS profile FROM customers;

-- Individual fields, asserted rather than eyeballed.
WITH p AS (SELECT de_profile(name ORDER BY name) AS j FROM customers)
SELECT (j->>'n')::bigint = 5 AS ok FROM p;

WITH p AS (SELECT de_profile(name ORDER BY name) AS j FROM customers)
SELECT (j->>'nulls')::bigint = 1 AS ok FROM p;

WITH p AS (SELECT de_profile(name ORDER BY name) AS j FROM customers)
SELECT (j->>'min_len')::int = 3 AS ok FROM p;   -- 'bob'

WITH p AS (SELECT de_profile(name ORDER BY name) AS j FROM customers)
SELECT (j->>'max_len')::int = 11 AS ok FROM p;  -- 'christopher'

-- Distinct sampling: 'alice' appears twice but is sampled once.
WITH p AS (SELECT de_profile(name ORDER BY name) AS j FROM customers)
SELECT j->'samples' = '["alice","bob","christopher"]'::jsonb AS ok FROM p;

-- Polymorphic: the same aggregate works on any type, via the type's output function.
SELECT (de_profile(id ORDER BY id)->>'n')::bigint = 5 AS ok FROM customers;
SELECT de_profile(id ORDER BY id)->'samples' = '["1","2","3","4","5"]'::jsonb AS ok
FROM customers;

-- Length is measured in characters, not bytes.
CREATE TEMP TABLE accents(v text);
INSERT INTO accents VALUES ('Café');
SELECT (de_profile(v)->>'max_len')::int = 4 AS ok FROM accents;

-- Zero rows must not crash: the final function has to cope with a NULL state.
SELECT (de_profile(name)->>'n')::bigint = 0 AS ok
FROM customers WHERE false;

-- All-NULL input.
CREATE TEMP TABLE allnull(v text);
INSERT INTO allnull VALUES (NULL), (NULL);
SELECT (de_profile(v)->>'nulls')::bigint = 2 AS ok FROM allnull;
SELECT de_profile(v)->'samples' = '[]'::jsonb AS ok FROM allnull;

-- GROUP BY: one independent transition state per group.
SELECT g, (de_profile(v ORDER BY v)->>'n')::bigint AS n
FROM (VALUES ('a','x'),('a','y'),('b','z')) t(g,v)
GROUP BY g ORDER BY g;

-- An `internal` transition state cannot cross a parallel worker boundary
-- without SERIALFUNC/DESERIALFUNC, so even with parallelism forced on, the
-- planner will not choose a partial aggregate. Lesson 04 fixes exactly this.
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;

CREATE TABLE big(v int);
INSERT INTO big SELECT g % 1000 FROM generate_series(1, 50000) g;
ANALYZE big;

-- EXPLAIN cannot be used as a subquery, so capture its output into a table
-- with a DO block. The same idiom appears in lessons 04 and 05.
CREATE TEMP TABLE plan_lines(l text);
DO $$
DECLARE r record;
BEGIN
    FOR r IN EXPLAIN (COSTS OFF) SELECT de_profile(v) FROM big LOOP
        INSERT INTO plan_lines VALUES (r."QUERY PLAN");
    END LOOP;
END $$;

SELECT count(*) = 0 AS ok FROM plan_lines WHERE l LIKE '%Partial Aggregate%';

DROP TABLE big;
RESET ALL;

-- Volatility is a promise, and this aggregate cannot keep the IMMUTABLE one:
-- it renders values through their type's output function, and timestamptz_out
-- is itself only STABLE. The same two rows profile differently under two time
-- zones, so the declaration must be STABLE. (Lesson 01 teaches this rule; an
-- earlier version of THIS file broke it.)
SELECT provolatile = 's' AS ok FROM pg_proc WHERE proname = 'de_profile_trans';

CREATE TEMP TABLE tsprofile(v timestamptz);
INSERT INTO tsprofile VALUES ('2020-01-01 00:00:00+00'), ('2021-06-01 12:00:00+00');

-- Profile the SAME rows under two time zones and compare the rendered sample.
-- Asserting on the sample rather than on min_len is deliberate: under the
-- DateStyle pg_regress runs with, both zones happen to render to the same
-- LENGTH, so a min_len assertion would pass while proving nothing.
SET TimeZone = 'UTC';
CREATE TEMP TABLE prof_utc AS
    SELECT de_profile(v ORDER BY v)->'samples'->>0 AS sample FROM tsprofile;
SET TimeZone = 'Asia/Kolkata';
CREATE TEMP TABLE prof_ist AS
    SELECT de_profile(v ORDER BY v)->'samples'->>0 AS sample FROM tsprofile;
RESET TimeZone;

-- Same input, different output => not IMMUTABLE. This assertion is the reason
-- the declaration says STABLE.
SELECT (SELECT sample FROM prof_utc) <> (SELECT sample FROM prof_ist) AS ok;

DROP EXTENSION de_profile;
