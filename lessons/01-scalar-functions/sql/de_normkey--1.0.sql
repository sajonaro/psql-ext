\echo Use "CREATE EXTENSION de_normkey" to load this file. \quit

-- Each of these three markers is a promise the planner acts on:
--   IMMUTABLE     -- same input always gives same output, so the result can be
--                    constant-folded and the function used in an expression index.
--   STRICT        -- returns NULL for NULL input, so the server skips the call
--                    entirely and our C code never sees a NULL argument.
--   PARALLEL SAFE -- no side effects and no reliance on backend-local state, so
--                    the function may run inside a parallel worker.
-- Lying here does not produce an error; it produces wrong results at scale.
CREATE FUNCTION de_normkey(text) RETURNS text
AS 'MODULE_PATHNAME', 'de_normkey'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

COMMENT ON FUNCTION de_normkey(text) IS
  'Fold a string to a stable join/dedup key: accents removed, lowercased, '
  'punctuation dropped, whitespace collapsed and trimmed.';
