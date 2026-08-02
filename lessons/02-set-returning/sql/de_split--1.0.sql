\echo Use "CREATE EXTENSION de_split" to load this file. \quit

-- Declaring OUT parameters is what makes the return type a known composite.
-- The C code asks for that descriptor back at runtime via get_call_result_type,
-- which is how one C function can serve several row shapes.
CREATE FUNCTION de_split_line(line text, delim text,
                             OUT idx int, OUT val text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'de_split_line'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

COMMENT ON FUNCTION de_split_line(text, text) IS
  'Explode a delimited line into (idx, val) rows, value-per-call protocol.';

-- Identical contract, different protocol underneath. Lesson 02 exists to let
-- you diff the two implementations.
CREATE FUNCTION de_split_line_mat(line text, delim text,
                                 OUT idx int, OUT val text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'de_split_line_mat'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

COMMENT ON FUNCTION de_split_line_mat(text, text) IS
  'Explode a delimited line into (idx, val) rows, materialize protocol.';
