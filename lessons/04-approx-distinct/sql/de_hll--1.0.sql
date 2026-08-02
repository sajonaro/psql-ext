\echo Use "CREATE EXTENSION de_hll" to load this file. \quit

CREATE FUNCTION de_hll_trans(internal, anyelement) RETURNS internal
AS 'MODULE_PATHNAME', 'de_hll_trans'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION de_hll_final(internal) RETURNS bigint
AS 'MODULE_PATHNAME', 'de_hll_final'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION de_hll_combine(internal, internal) RETURNS internal
AS 'MODULE_PATHNAME', 'de_hll_combine'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

-- SERIALFUNC turns the opaque C state into a bytea that can be shipped down a
-- shared-memory queue from a parallel worker to the leader.
CREATE FUNCTION de_hll_serial(internal) RETURNS bytea
AS 'MODULE_PATHNAME', 'de_hll_serial'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

-- DESERIALFUNC rebuilds it on the other side. The second `internal` argument is
-- a required dummy: it exists only so the function cannot be called from SQL by
-- an ordinary user, since no user can produce a value of type internal.
CREATE FUNCTION de_hll_deserial(bytea, internal) RETURNS internal
AS 'MODULE_PATHNAME', 'de_hll_deserial'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE de_approx_distinct(anyelement) (
    SFUNC        = de_hll_trans,
    STYPE        = internal,
    FINALFUNC    = de_hll_final,
    COMBINEFUNC  = de_hll_combine,
    SERIALFUNC   = de_hll_serial,
    DESERIALFUNC = de_hll_deserial,
    PARALLEL     = SAFE
);

COMMENT ON AGGREGATE de_approx_distinct(anyelement) IS
  'Approximate distinct count (HyperLogLog, precision 12, ~1.6% error, 4KB state)';
