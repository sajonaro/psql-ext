\echo Use "CREATE EXTENSION de_anatomy" to load this file. \quit

CREATE FUNCTION de_anatomy_hello() RETURNS text
AS 'MODULE_PATHNAME', 'de_anatomy_hello'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION de_anatomy_version() RETURNS text
AS 'MODULE_PATHNAME', 'de_anatomy_version'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
