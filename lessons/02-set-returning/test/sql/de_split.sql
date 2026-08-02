CREATE EXTENSION de_split;

-- Basic explode of a delimited line into numbered rows.
SELECT idx, val FROM de_split_line('a|b|c', '|') ORDER BY idx;

-- Both implementations must agree, row for row, in BOTH directions. EXCEPT ALL
-- is one-directional: A EXCEPT ALL B is empty whenever B is a superset of A, so
-- a single-sided check would pass even if the materialize version emitted extra
-- rows. The symmetric difference is what actually pins the two together.
SELECT count(*) = 0 AS ok
FROM (
    (SELECT idx, val FROM de_split_line('x;y;;z', ';')
     EXCEPT ALL
     SELECT idx, val FROM de_split_line_mat('x;y;;z', ';'))
    UNION ALL
    (SELECT idx, val FROM de_split_line_mat('x;y;;z', ';')
     EXCEPT ALL
     SELECT idx, val FROM de_split_line('x;y;;z', ';'))
) d;

-- ...and the materialize version is asserted on its own terms too, not only
-- relatively, so that a shared bug in both cannot hide. These mirror the
-- value-per-call assertions below.
SELECT idx, val FROM de_split_line_mat('a|b|c', '|') ORDER BY idx;
SELECT array_agg(idx || '|' || val ORDER BY idx) = ARRAY['1|a','2|b','3|c'] AS ok
FROM de_split_line_mat('a|b|c', '|');
SELECT count(*) = 4 AS ok FROM de_split_line_mat('x;y;;z', ';');
SELECT val = '' AS ok FROM de_split_line_mat('x;y;;z', ';') WHERE idx = 3;
SELECT count(*) = 1 AS ok FROM de_split_line_mat('solo', '|');
SELECT count(*) = 1 AS ok FROM de_split_line_mat('', '|');
SELECT count(*) = 0 AS ok FROM de_split_line_mat(NULL, '|');

-- Empty fields are preserved, not skipped: position matters in a CSV line.
SELECT count(*) = 4 AS ok FROM de_split_line('x;y;;z', ';');
SELECT val = '' AS ok FROM de_split_line('x;y;;z', ';') WHERE idx = 3;

-- A line with no delimiter is one field.
SELECT count(*) = 1 AS ok FROM de_split_line('solo', '|');

-- Empty input is one empty field, matching string_to_array semantics.
SELECT count(*) = 1 AS ok FROM de_split_line('', '|');

-- Multi-character delimiters.
SELECT array_agg(val ORDER BY idx) = ARRAY['a','b','c'] AS ok
FROM de_split_line('a<->b<->c', '<->');

-- An empty delimiter is a user error, not a hang. Should raise.
SELECT de_split_line('abc', '');

-- STRICT: no rows at all for NULL input.
SELECT count(*) = 0 AS ok FROM de_split_line(NULL, '|');

-- The set-returning function composes in the FROM clause with LATERAL, which
-- is the shape you actually use when exploding a column across a table.
CREATE TEMP TABLE raw(id int, line text);
INSERT INTO raw VALUES (1, 'p|q'), (2, 'r');
SELECT r.id, s.idx, s.val
FROM raw r, LATERAL de_split_line(r.line, '|') s
ORDER BY r.id, s.idx;

-- An SRF without a ROWS clause gets pg_proc.prorows = 1000. In a LATERAL join
-- that estimate multiplies by the outer row count and wrecks the plan, so the
-- declared estimate is worth pinning.
SELECT prorows = 10 AS ok FROM pg_proc WHERE proname = 'de_split_line';
SELECT prorows = 10 AS ok FROM pg_proc WHERE proname = 'de_split_line_mat';

DROP EXTENSION de_split;
