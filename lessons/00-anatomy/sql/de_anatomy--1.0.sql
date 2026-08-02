-- Guard against being run directly with psql instead of by CREATE EXTENSION.
\echo Use "CREATE EXTENSION de_anatomy" to load this file. \quit

-- MODULE_PATHNAME is textually replaced with the control file's
-- module_pathname at install time, so this script never hardcodes a path.
-- The second string is the C symbol name inside that library.
CREATE FUNCTION de_anatomy_hello() RETURNS text
AS 'MODULE_PATHNAME', 'de_anatomy_hello'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
