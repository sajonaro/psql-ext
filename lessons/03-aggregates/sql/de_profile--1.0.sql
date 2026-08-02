\echo Use "CREATE EXTENSION de_profile" to load this file. \quit

-- STABLE, not IMMUTABLE -- and this one is worth dwelling on, because the first
-- version of this lesson got it wrong.
--
-- The transition function renders each value through its type's OUTPUT function
-- (see de_profile.c). Some of those are themselves only STABLE: timestamptz_out
-- formats according to the session's TimeZone, so the same two rows profile as
-- min_len 22 under UTC and min_len 25 under Asia/Kolkata. A function is only
-- IMMUTABLE if the same inputs always give the same result -- and these do not.
--
-- Declaring it IMMUTABLE would not raise an error. It would let the planner
-- constant-fold a result that is not constant, and let you build an expression
-- index whose entries silently disagree with a later query run in another time
-- zone. That is exactly the failure lesson 01 warns about, and this lesson
-- committed it: a good reminder that the rule is easy to state and easy to miss.
--
-- The transition function is also deliberately NOT STRICT. A strict transition
-- function is skipped entirely when the input value is NULL -- which would make
-- it impossible for this aggregate to count NULLs, the single most useful number
-- in a data profile.
CREATE FUNCTION de_profile_trans(internal, anyelement) RETURNS internal
AS 'MODULE_PATHNAME', 'de_profile_trans'
LANGUAGE C STABLE PARALLEL SAFE;

-- Also not strict: with zero input rows the state is NULL, and we still want a
-- well-formed profile back rather than NULL.
CREATE FUNCTION de_profile_final(internal) RETURNS jsonb
AS 'MODULE_PATHNAME', 'de_profile_final'
LANGUAGE C STABLE PARALLEL SAFE;

CREATE FUNCTION de_profile_combine(internal, internal) RETURNS internal
AS 'MODULE_PATHNAME', 'de_profile_combine'
LANGUAGE C STABLE PARALLEL SAFE;

-- CREATE AGGREGATE is just wiring: it names the C functions that play each role.
-- STYPE = internal means the state is an opaque C pointer that SQL can never
-- touch. That is efficient, and it is also why this aggregate cannot yet be
-- parallelized -- see Lesson 04.
CREATE AGGREGATE de_profile(anyelement) (
    SFUNC       = de_profile_trans,
    STYPE       = internal,
    FINALFUNC   = de_profile_final,
    COMBINEFUNC = de_profile_combine,
    PARALLEL    = SAFE
);

COMMENT ON AGGREGATE de_profile(anyelement) IS
  'One-pass column profile: {n, nulls, min_len, max_len, samples}';
