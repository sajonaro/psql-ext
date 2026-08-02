/*
 * Lesson 05 -- a custom type, and the operator class that makes it indexable.
 *
 * Storing versions as text works right up to the moment you sort them:
 * '1.10.0' < '1.9.0' is true as text and wrong as a version. You can work
 * around it with string_to_array and casts in every query, or you can teach the
 * database what a version is once.
 *
 * A type is two functions (in and out) plus a description of its storage.
 * Making it *useful* -- sortable, indexable, groupable -- is the operator class.
 */
#include "postgres.h"
#include "fmgr.h"

PG_MODULE_MAGIC;

/*
 * Fixed-length, pass-by-reference. Twelve bytes is well over the 8-byte limit
 * for pass-by-value, so every function receives a pointer.
 *
 * sizeof(Semver) must equal the INTERNALLENGTH in the SQL script and the
 * ALIGNMENT must match the strictest member (int32 -> int4). Disagreement here
 * does not fail loudly; it silently misreads every stored value. The static
 * assertion below turns that silent corruption into a compile error: if a
 * future edit adds a member or changes a width, the build stops instead of the
 * data rotting.
 */
typedef struct Semver
{
	int32		major;
	int32		minor;
	int32		patch;
} Semver;

StaticAssertDecl(sizeof(Semver) == 12,
				 "sizeof(Semver) must match INTERNALLENGTH = 12 in de_semver--1.0.sql");

#define DatumGetSemverP(X)		((Semver *) DatumGetPointer(X))
#define PG_GETARG_SEMVER_P(n)	DatumGetSemverP(PG_GETARG_DATUM(n))
#define PG_RETURN_SEMVER_P(x)	PG_RETURN_POINTER(x)

/* Parse one non-negative integer component, advancing *s past it. */
static int32
parse_component(const char **s, const char *whole)
{
	const char *p = *s;
	long		val = 0;

	if (*p < '0' || *p > '9')
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid input syntax for type semver: \"%s\"", whole),
				 errdetail("Expected a non-negative integer component.")));

	while (*p >= '0' && *p <= '9')
	{
		val = val * 10 + (*p - '0');
		if (val > PG_INT32_MAX)
			ereport(ERROR,
					(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
					 errmsg("semver component out of range in \"%s\"", whole)));
		p++;
	}

	*s = p;
	return (int32) val;
}

PG_FUNCTION_INFO_V1(semver_in);

Datum
semver_in(PG_FUNCTION_ARGS)
{
	/*
	 * The input function receives a C string -- this is the one place in the
	 * type system where you get a NUL-terminated char*. It is called for every
	 * literal, every COPY FROM field and every client-supplied text value, so
	 * it is also the type's only line of defence: anything it accepts becomes
	 * bytes on disk that every other function must then cope with.
	 */
	const char *str = PG_GETARG_CSTRING(0);
	const char *p = str;
	Semver	   *result;
	int32		major,
				minor,
				patch;

	major = parse_component(&p, str);
	if (*p++ != '.')
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid input syntax for type semver: \"%s\"", str),
				 errdetail("Expected major.minor.patch.")));

	minor = parse_component(&p, str);
	if (*p++ != '.')
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid input syntax for type semver: \"%s\"", str),
				 errdetail("Expected major.minor.patch.")));

	patch = parse_component(&p, str);

	/* Trailing junk is an error, not something to ignore. */
	if (*p != '\0')
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid input syntax for type semver: \"%s\"", str),
				 errdetail("Unexpected characters after the patch component.")));

	result = (Semver *) palloc(sizeof(Semver));
	result->major = major;
	result->minor = minor;
	result->patch = patch;

	PG_RETURN_SEMVER_P(result);
}

PG_FUNCTION_INFO_V1(semver_out);

Datum
semver_out(PG_FUNCTION_ARGS)
{
	Semver	   *v = PG_GETARG_SEMVER_P(0);

	/*
	 * The output function must return a palloc'd C string, and it must be the
	 * exact inverse of the input function -- pg_dump relies on that, so a
	 * mismatch turns into data loss on the next restore.
	 */
	PG_RETURN_CSTRING(psprintf("%d.%d.%d", v->major, v->minor, v->patch));
}

/*
 * The three-way comparison. Everything else in this file, and the entire btree
 * operator class, is a view onto this one function.
 */
static int
semver_cmp_internal(const Semver *a, const Semver *b)
{
	if (a->major != b->major)
		return (a->major < b->major) ? -1 : 1;
	if (a->minor != b->minor)
		return (a->minor < b->minor) ? -1 : 1;
	if (a->patch != b->patch)
		return (a->patch < b->patch) ? -1 : 1;
	return 0;
}

PG_FUNCTION_INFO_V1(semver_cmp);

Datum
semver_cmp(PG_FUNCTION_ARGS)
{
	/*
	 * This is btree support function 1. The index calls it while descending the
	 * tree, so it must be a total order and it must be consistent with the
	 * `=` operator in the same operator class -- if cmp says 0 but `=` says
	 * false, index scans and sequential scans return different rows.
	 */
	PG_RETURN_INT32(semver_cmp_internal(PG_GETARG_SEMVER_P(0),
										PG_GETARG_SEMVER_P(1)));
}

/* The six boolean operators. Thin by design: one source of truth above. */
#define SEMVER_BOOL_OP(name, op)										\
	PG_FUNCTION_INFO_V1(name);											\
	Datum																\
	name(PG_FUNCTION_ARGS)												\
	{																	\
		PG_RETURN_BOOL(semver_cmp_internal(PG_GETARG_SEMVER_P(0),		\
										   PG_GETARG_SEMVER_P(1)) op 0); \
	}

SEMVER_BOOL_OP(semver_lt, <)
SEMVER_BOOL_OP(semver_le, <=)
SEMVER_BOOL_OP(semver_eq, ==)
SEMVER_BOOL_OP(semver_ne, !=)
SEMVER_BOOL_OP(semver_ge, >=)
SEMVER_BOOL_OP(semver_gt, >)

/*
 * min() and max() are NOT free.
 *
 * It is tempting to assume that once a type is ordered, `max(v)` works -- the
 * database knows which of two values is bigger, so what else does it need? But
 * `max` is not one polymorphic function in PostgreSQL; it is a family of
 * per-type aggregates (`\da+ max` lists them), each with its own two-argument
 * transition function. Without one for `semver`, the parser reports
 * "function max(semver) does not exist".
 *
 * These two are those transition functions. They are also the reason `max(v)`
 * on an indexed column can become an index scan rather than a full aggregate:
 * the SORTOP in CREATE AGGREGATE tells the planner "this aggregate is the
 * first row of an ORDER BY using this operator", and the operator belongs to
 * our btree opclass, so the index can answer it directly.
 */
PG_FUNCTION_INFO_V1(semver_larger);

Datum
semver_larger(PG_FUNCTION_ARGS)
{
	Semver	   *a = PG_GETARG_SEMVER_P(0);
	Semver	   *b = PG_GETARG_SEMVER_P(1);

	PG_RETURN_SEMVER_P(semver_cmp_internal(a, b) >= 0 ? a : b);
}

PG_FUNCTION_INFO_V1(semver_smaller);

Datum
semver_smaller(PG_FUNCTION_ARGS)
{
	Semver	   *a = PG_GETARG_SEMVER_P(0);
	Semver	   *b = PG_GETARG_SEMVER_P(1);

	PG_RETURN_SEMVER_P(semver_cmp_internal(a, b) <= 0 ? a : b);
}
