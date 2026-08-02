/*
 * Lesson 00 -- the anatomy of an extension.
 *
 * The whole job of this file is to expose two C functions to SQL. Everything
 * else in the directory is packaging around it.
 */

/*
 * postgres.h must come first, always. It establishes the type definitions and
 * platform configuration that every other server header assumes is already in
 * place. Including anything before it produces confusing compile errors.
 */
#include "postgres.h"

#include "fmgr.h"			/* the function-call interface (Datum, PG_FUNCTION_ARGS) */
#include "utils/builtins.h" /* cstring_to_text() */

/*
 * Every loadable module must contain exactly one of these, exactly once. It
 * stamps the .so with the server's major version, ABI and key compile-time
 * settings. If you load a library built against a different server, PostgreSQL
 * refuses it here instead of crashing later on a mismatched struct layout.
 */
PG_MODULE_MAGIC;

/*
 * PG_FUNCTION_INFO_V1 emits a small descriptor function telling the server this
 * symbol uses the "version 1" calling convention: one argument
 * (FunctionCallInfo), one return value (Datum). Forget it, and CREATE FUNCTION
 * ... LANGUAGE C fails with "incompatible library".
 */
PG_FUNCTION_INFO_V1(de_anatomy_hello);

Datum
de_anatomy_hello(PG_FUNCTION_ARGS)
{
	/*
	 * cstring_to_text palloc's a varlena `text` value: a 4-byte length header
	 * followed by the bytes, with no NUL terminator. SQL text is never a C
	 * string, which is why converting is always explicit.
	 *
	 * The allocation comes from the current memory context, which the executor
	 * resets after this tuple is processed. We do not free it -- that is the
	 * point of contexts, and manually freeing is how you get double frees.
	 */
	PG_RETURN_TEXT_P(cstring_to_text("hello from C"));
}

PG_FUNCTION_INFO_V1(de_anatomy_version);

Datum
de_anatomy_version(PG_FUNCTION_ARGS)
{
	/*
	 * Note this symbol is compiled into the same .so as the 1.0 function. A
	 * shared library holds every version's code; the SQL scripts decide which
	 * symbols are actually reachable from SQL at a given extension version.
	 */
	PG_RETURN_TEXT_P(cstring_to_text("1.1"));
}
