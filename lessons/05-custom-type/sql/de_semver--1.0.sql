\echo Use "CREATE EXTENSION de_semver" to load this file. \quit

-- A chicken-and-egg problem: semver_in must return semver, but semver cannot be
-- defined until its input function exists. The shell type breaks the cycle --
-- it reserves the name and gives the functions something to refer to.
CREATE TYPE semver;

CREATE FUNCTION semver_in(cstring) RETURNS semver
AS 'MODULE_PATHNAME', 'semver_in'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION semver_out(semver) RETURNS cstring
AS 'MODULE_PATHNAME', 'semver_out'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

-- Now the real definition. INTERNALLENGTH is the sizeof() of our C struct;
-- getting it wrong corrupts every value of the type on disk.
CREATE TYPE semver (
    INPUT          = semver_in,
    OUTPUT         = semver_out,
    INTERNALLENGTH = 12,        -- three int32s
    ALIGNMENT      = int4,      -- must match the struct's strictest member
    STORAGE        = plain      -- fixed length: never compressed, never TOASTed
);

COMMENT ON TYPE semver IS 'Semantic version: major.minor.patch, compared numerically';

-- One comparison function does the real work; everything else is a thin wrapper.
CREATE FUNCTION semver_cmp(semver, semver) RETURNS int
AS 'MODULE_PATHNAME', 'semver_cmp'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION semver_lt(semver, semver) RETURNS boolean
AS 'MODULE_PATHNAME', 'semver_lt' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION semver_le(semver, semver) RETURNS boolean
AS 'MODULE_PATHNAME', 'semver_le' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION semver_eq(semver, semver) RETURNS boolean
AS 'MODULE_PATHNAME', 'semver_eq' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION semver_ne(semver, semver) RETURNS boolean
AS 'MODULE_PATHNAME', 'semver_ne' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION semver_ge(semver, semver) RETURNS boolean
AS 'MODULE_PATHNAME', 'semver_ge' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION semver_gt(semver, semver) RETURNS boolean
AS 'MODULE_PATHNAME', 'semver_gt' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

-- COMMUTATOR and NEGATOR are not documentation: the planner rewrites
-- expressions with them (turning `const < col` into `col > const` so an index
-- can be used). RESTRICT/JOIN name the selectivity estimators, without which
-- every comparison gets a default guess and the plans get worse.
CREATE OPERATOR < (
    LEFTARG = semver, RIGHTARG = semver, PROCEDURE = semver_lt,
    COMMUTATOR = >, NEGATOR = >=, RESTRICT = scalarltsel, JOIN = scalarltjoinsel);
CREATE OPERATOR <= (
    LEFTARG = semver, RIGHTARG = semver, PROCEDURE = semver_le,
    COMMUTATOR = >=, NEGATOR = >, RESTRICT = scalarlesel, JOIN = scalarlejoinsel);
CREATE OPERATOR = (
    LEFTARG = semver, RIGHTARG = semver, PROCEDURE = semver_eq,
    COMMUTATOR = =, NEGATOR = <>, RESTRICT = eqsel, JOIN = eqjoinsel,
    MERGES);
CREATE OPERATOR <> (
    LEFTARG = semver, RIGHTARG = semver, PROCEDURE = semver_ne,
    COMMUTATOR = <>, NEGATOR = =, RESTRICT = neqsel, JOIN = neqjoinsel);
CREATE OPERATOR >= (
    LEFTARG = semver, RIGHTARG = semver, PROCEDURE = semver_ge,
    COMMUTATOR = <=, NEGATOR = <, RESTRICT = scalargesel, JOIN = scalargejoinsel);
CREATE OPERATOR > (
    LEFTARG = semver, RIGHTARG = semver, PROCEDURE = semver_gt,
    COMMUTATOR = <, NEGATOR = <=, RESTRICT = scalargtsel, JOIN = scalargtjoinsel);

-- The operator class is the contract between our type and the btree access
-- method. The strategy numbers are btree's fixed vocabulary -- 1 means "less
-- than" to every btree index in the system -- and FUNCTION 1 is the three-way
-- comparison btree calls while descending the tree.
--
-- DEFAULT means CREATE INDEX ON releases (v) picks this without being told.
CREATE OPERATOR CLASS semver_ops
DEFAULT FOR TYPE semver USING btree AS
    OPERATOR 1 <,
    OPERATOR 2 <=,
    OPERATOR 3 =,
    OPERATOR 4 >=,
    OPERATOR 5 >,
    FUNCTION 1 semver_cmp(semver, semver);

-- The opclass buys ORDER BY, DISTINCT, GROUP BY, merge joins and CREATE INDEX.
-- It does NOT buy min() and max(): those are per-type aggregates, one pair per
-- type in the whole system (`\da+ max`), and a new type needs its own.
CREATE FUNCTION semver_larger(semver, semver) RETURNS semver
AS 'MODULE_PATHNAME', 'semver_larger' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION semver_smaller(semver, semver) RETURNS semver
AS 'MODULE_PATHNAME', 'semver_smaller' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

-- SORTOP is the payoff for having built the opclass first: it tells the planner
-- that max(v) is "the last row of an ORDER BY v", so an index on v can answer
-- it with a single descending fetch instead of reading the table.
CREATE AGGREGATE max(semver) (
    SFUNC = semver_larger, STYPE = semver, COMBINEFUNC = semver_larger,
    SORTOP = >, PARALLEL = SAFE);
CREATE AGGREGATE min(semver) (
    SFUNC = semver_smaller, STYPE = semver, COMBINEFUNC = semver_smaller,
    SORTOP = <, PARALLEL = SAFE);
