\echo Use "CREATE EXTENSION de_split" to load this file. \quit

-- ROWS 10 is not decoration. A set-returning function's default row estimate is
-- 1000 (pg_proc.prorows), so without this the planner believes a two-field line
-- explodes into a thousand rows. In the LATERAL shape this lesson recommends,
-- that estimate multiplies by the outer table's row count -- a 100k-row import
-- is costed as 100 million rows, and the planner picks a hash join and a big
-- sort for a result that is actually a few hundred thousand rows.
-- Ten is a defensible guess for a delimited line. There is no way to express
-- "it depends on the delimiter" without a support function (see the exercises).

-- Declaring OUT parameters is what makes the return type a known composite.
-- The C code asks for that descriptor back at runtime via get_call_result_type,
-- which is how one C function can serve several row shapes.
CREATE FUNCTION de_split_line(line text, delim text,
                             OUT idx int, OUT val text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'de_split_line'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE
ROWS 10;

COMMENT ON FUNCTION de_split_line(text, text) IS
  'Explode a delimited line into (idx, val) rows, value-per-call protocol.';

-- Identical contract, different protocol underneath. Lesson 02 exists to let
-- you diff the two implementations.
CREATE FUNCTION de_split_line_mat(line text, delim text,
                                 OUT idx int, OUT val text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'de_split_line_mat'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE
ROWS 10;

COMMENT ON FUNCTION de_split_line_mat(text, text) IS
  'Explode a delimited line into (idx, val) rows, materialize protocol.';
