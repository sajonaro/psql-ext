CREATE EXTENSION de_semver;

-- Input and output round trip.
SELECT '1.2.3'::semver::text = '1.2.3' AS ok;
SELECT '0.0.0'::semver::text = '0.0.0' AS ok;
SELECT '10.20.30'::semver::text = '10.20.30' AS ok;

-- Ordering is numeric per component, which is the entire point: as text,
-- '1.10.0' sorts before '1.9.0' and that is wrong.
SELECT ('1.10.0'::semver > '1.9.0'::semver) AS ok;
SELECT ('1.10.0' > '1.9.0') AS ok;   -- text comparison: expected to be false
SELECT ('2.0.0'::semver > '1.99.99'::semver) AS ok;
SELECT ('1.2.3'::semver = '1.2.3'::semver) AS ok;
SELECT ('1.2.3'::semver <> '1.2.4'::semver) AS ok;
SELECT ('1.2.3'::semver <= '1.2.3'::semver) AS ok;
SELECT ('1.2.3'::semver >= '1.2.3'::semver) AS ok;

-- semver_cmp is the support function the btree opclass actually calls.
SELECT semver_cmp('1.0.0', '1.0.1') < 0 AS ok;
SELECT semver_cmp('1.0.1', '1.0.0') > 0 AS ok;
SELECT semver_cmp('1.0.0', '1.0.0') = 0 AS ok;

-- Malformed input must raise, with a useful message.
SELECT '1.2'::semver;
SELECT '1.2.3.4'::semver;
SELECT 'a.b.c'::semver;
SELECT '-1.0.0'::semver;
SELECT ''::semver;

-- ORDER BY uses the operator class.
CREATE TABLE releases(v semver, note text);
INSERT INTO releases VALUES
    ('1.9.0','nine'), ('1.10.0','ten'), ('0.1.0','early'), ('2.0.0','two');

-- The alias is load-bearing. `SELECT v::text FROM releases ORDER BY v` sorts
-- by TEXT: a bare name in ORDER BY resolves to an output column before a table
-- column, and the output column here is the cast. Aliasing it `version` leaves
-- `v` unambiguously the semver column. This is the lesson's own bug, hiding in
-- the lesson's own test.
SELECT v::text AS version FROM releases ORDER BY v;

-- min() and max() are not free: they are per-type aggregates, declared in the
-- extension script with SORTOP pointing back at our operators.
SELECT max(v)::text = '2.0.0' AS ok FROM releases;
SELECT min(v)::text = '0.1.0' AS ok FROM releases;

-- DISTINCT and GROUP BY need equality, which the opclass also provides.
SELECT count(DISTINCT v) = 4 AS ok FROM releases;

-- The payoff: the planner can use a btree index on a user-defined type.
CREATE INDEX releases_v_idx ON releases (v);
ANALYZE releases;
SET enable_seqscan = off;

CREATE TEMP TABLE plan_lines(l text);
DO $$
DECLARE r record;
BEGIN
    FOR r IN EXPLAIN (COSTS OFF) SELECT note FROM releases WHERE v > '1.0.0'::semver LOOP
        INSERT INTO plan_lines VALUES (r."QUERY PLAN");
    END LOOP;
END $$;
SELECT count(*) > 0 AS ok FROM plan_lines WHERE l LIKE '%Index%Scan%';

-- And the indexed query returns the right rows.
SELECT count(*) = 3 AS ok FROM releases WHERE v > '1.0.0'::semver;

RESET ALL;
DROP TABLE releases;
DROP EXTENSION de_semver;
