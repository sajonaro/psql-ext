\echo Use "ALTER EXTENSION de_anatomy UPDATE TO '1.1'" to load this file. \quit

-- Upgrade scripts contain only the delta. PostgreSQL finds a path from the
-- installed version to the requested one by chaining these files by name.
CREATE FUNCTION de_anatomy_version() RETURNS text
AS 'MODULE_PATHNAME', 'de_anatomy_version'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
