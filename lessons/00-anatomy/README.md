# Lesson 00 — Anatomy of an Extension

The smallest extension that does something real. Two C functions, one shared
library, and the packaging that turns them into SQL you can call.

## 1. What you'll learn

- **PGXS** — PostgreSQL's build system for out-of-tree extensions. It hands you
  the exact compiler flags, include paths and install directories of the server
  you are building against, so you never hardcode a path or a `-I` flag.
- **The control file** — the four lines of metadata `CREATE EXTENSION` reads to
  decide which SQL script to run and which shared library that script's
  functions live in.
- **Versioned SQL scripts** — why an extension ships `--1.0.sql`, `--1.1.sql`
  *and* `--1.0--1.1.sql`, and how PostgreSQL chains them.
- **What `CREATE EXTENSION` actually does** — it is not magic: it runs a plain
  SQL script and records ownership of everything that script creates.

## 2. Run it

```bash
make lesson N=00
```

Expected: `All 1 tests passed.`

That target compiles `src/de_anatomy.c` inside the container, `make install`s
the resulting `.so` and the SQL scripts into the running server, and then runs
`test/sql/de_anatomy.sql` through `pg_regress`, diffing the output byte-for-byte
against `test/expected/de_anatomy.out`.

## 3. The diagram

![Build pipeline](build-pipeline.svg)

The left half is **install time**. `src/de_anatomy.c` goes through PGXS, which
compiles it into `de_anatomy.so` and copies that file into the directory
`pg_config --pkglibdir` reports — the same directory the control file refers to
by the symbolic name `$libdir`. In parallel, the `.control` file and the `sql/`
scripts are copied verbatim into `sharedir/extension/`. Nothing has touched the
database yet: at this point the server's filesystem simply contains a library
and some text files it has never read.

The right half is **run time**. `CREATE EXTENSION de_anatomy` reads the control
file, picks the script for the requested version, and executes it. Each
`CREATE FUNCTION` in that script writes a `pg_proc` row whose `probin` column
holds the library path and whose `prosrc` column holds the C symbol name. The
library is still not loaded. Only when a backend actually evaluates
`SELECT de_anatomy_hello()` does it read that catalog row, `dlopen()` the
library if it is not already mapped into this backend's address space, resolve
the symbol, and call it. Loading is lazy and per-backend — which is why the very
first call in a fresh session is measurably slower than the second.

## 4. The five files

| File | Its job |
|---|---|
| `Makefile` | Eleven lines of PGXS boilerplate, under a much larger volume of comments. Declares the extension name, the SQL files to install, the library to build and the regression test to run; `include $(PGXS)` supplies `all`, `install`, `clean` and `installcheck`. |
| `de_anatomy.control` | Metadata read by `CREATE EXTENSION`: the default version, the `$libdir` path of the shared library, and whether the extension may be relocated to another schema. |
| `sql/de_anatomy--*.sql` | The SQL surface. Binds SQL function names to C symbols. Installed into `sharedir/extension/`, never compiled. |
| `src/de_anatomy.c` | The implementation. Compiles to `de_anatomy.so`; holds `PG_MODULE_MAGIC` and the V1 entry points. |
| `test/sql/` + `test/expected/` | `pg_regress` input and expected output. The `.out` file is *generated* by a first failing run and then verified by hand — never written from memory. |

## 5. Code walk

### `PG_MODULE_MAGIC;`

```c
PG_MODULE_MAGIC;
```

This macro expands to a struct constant embedded in the `.so` recording the
server's major version, the size of key internal types, and several
compile-time settings such as `NAMEDATALEN` and whether the build has float8
pass-by-value. When a backend `dlopen()`s the library it looks for this block
first and compares it against its own. A mismatch means the library was built
against a different server, and PostgreSQL raises a clean error rather than
running code that would read the wrong bytes out of a struct and crash the
backend. Exactly one per shared library — a second one is a link-time duplicate
symbol, and zero means the library is rejected as "incompatible".

### `PG_FUNCTION_INFO_V1(de_anatomy_hello);`

```c
PG_FUNCTION_INFO_V1(de_anatomy_hello);
```

This emits a small extra function, `pg_finfo_de_anatomy_hello`, which the server
calls to ask "what calling convention does this symbol use?". The answer is
*version 1*: the function takes a single `FunctionCallInfo` argument and returns
a `Datum`, with arguments and NULL-ness extracted through the `PG_GETARG_*`
macros. Without this descriptor, `CREATE FUNCTION ... LANGUAGE C` fails at
creation time with "incompatible library" — the server refuses to guess.

### `cstring_to_text("hello from C")`

```c
PG_RETURN_TEXT_P(cstring_to_text("hello from C"));
```

SQL `text` is a *varlena*: a 4-byte length header followed by raw bytes, with no
NUL terminator. A C string literal is neither, so the conversion has to be
explicit — `cstring_to_text` `palloc`s a new varlena and copies the bytes in.
The allocation comes from the current memory context, which the executor resets
once the tuple has been processed; we deliberately never `pfree` it. That is the
whole value proposition of memory contexts: cleanup is a property of the context,
not a discipline you have to maintain at every return path. `PG_RETURN_TEXT_P`
then wraps the pointer into a `Datum`.

## 6. Versioning

Three SQL scripts, three different jobs:

- **`sql/de_anatomy--1.0.sql`** — the complete surface *as of 1.0*. Run by
  `CREATE EXTENSION de_anatomy VERSION '1.0'`.
- **`sql/de_anatomy--1.1.sql`** — the complete surface *as of 1.1*. Run by a
  plain `CREATE EXTENSION de_anatomy`, because the control file's
  `default_version` is `1.1`. A fresh install must never have to replay history.
- **`sql/de_anatomy--1.0--1.1.sql`** — the **delta only**. Run by
  `ALTER EXTENSION de_anatomy UPDATE TO '1.1'` against an install that is
  already at 1.0.

`ALTER EXTENSION ... UPDATE` looks at the currently installed version, then
searches the `--from--to` scripts in `sharedir/extension/` for a path to the
target, chaining several hops if needed (1.0 → 1.1 → 1.2). It executes those
scripts in order and updates `pg_extension.extversion`. This is what lets a
production database move forward in place without dropping and recreating the
extension, which would cascade to every dependent object.

Note that the `.so` is *not* versioned. `de_anatomy_version` is compiled into the
same library as `de_anatomy_hello`; it simply is not reachable from SQL until an
upgrade script creates a `pg_proc` row pointing at it. The library holds every
version's code; the SQL scripts decide what is exposed.

The test walks exactly this path: install 1.0, assert `extversion` is `1.0`,
`ALTER EXTENSION ... UPDATE TO '1.1'`, assert `extversion` is `1.1`, then call
the newly reachable function.

## 7. Using this for real

Shipping 1.1 to a customer already running 1.0. This is the same mechanism
PostGIS and TimescaleDB use for every upgrade you have ever applied to them, and
it is most of the reason a pile of functions is worth packaging as an extension
at all.

The customer's database today:

```sql
CREATE EXTENSION de_anatomy VERSION '1.0';
\dx de_anatomy
SELECT de_anatomy_version();
```
```
    Name    | Version | Schema |                   Description
------------+---------+--------+--------------------------------------------------
 de_anatomy | 1.0     | public | Lesson 00: the anatomy of a PostgreSQL extension

ERROR:  function de_anatomy_version() does not exist
```

You ship 1.1 — which is a `make install` on that server, delivering the rebuilt
`.so`, the control file and the SQL scripts. **No database has changed yet.** But
every database on the server can now *see* the new version:

```sql
SELECT version, installed FROM pg_available_extension_versions WHERE name = 'de_anatomy';
SELECT * FROM pg_extension_update_paths('de_anatomy') WHERE path IS NOT NULL;
```
```
 version | installed
---------+-----------
 1.1     | f
 1.0     | t

 source | target |   path
--------+--------+----------
 1.0    | 1.1    | 1.0--1.1
```

The first view is PostgreSQL listing what it found in `sharedir/extension/`; the
second is it solving for a route between those files *by filename*. There is no
registry and no manifest: the filenames are the upgrade graph. The customer then
runs one statement:

```sql
ALTER EXTENSION de_anatomy UPDATE;   -- or UPDATE TO '1.1'
\dx de_anatomy
SELECT de_anatomy_version();
```
```
    Name    | Version | Schema |                   Description
------------+---------+--------+--------------------------------------------------
 de_anatomy | 1.1     | public | Lesson 00: the anatomy of a PostgreSQL extension

 de_anatomy_version
--------------------
 1.1
```

A bare `UPDATE` targets the control file's `default_version`. No `DROP
EXTENSION`, so nothing that depends on the extension's objects is cascaded away,
and the whole migration is one catalog transaction.

**The upgrade script is the deliverable, not the full script.**
`sql/de_anatomy--1.1.sql` (9 lines) is only ever run by a *fresh* install;
`sql/de_anatomy--1.0--1.1.sql` (7 lines, one `CREATE FUNCTION`) is what an
existing customer actually executes. Get the delta wrong and the two paths
diverge — a database installed fresh at 1.1 and a database upgraded to 1.1 stop
being the same database, and no test that only calls `CREATE EXTENSION` will
ever notice. That is why this lesson's test walks the upgrade path.

Cleanup:

```sql
DROP EXTENSION de_anatomy;
```

## 8. Exercises

**(a) Add `de_anatomy_pid()` as a 1.2 upgrade.**
Write a C function returning `MyProcPid` (declared in `miscadmin.h`) as an
`int4` — `PG_RETURN_INT32(MyProcPid)`. Add `sql/de_anatomy--1.1--1.2.sql`
creating it, add a matching `sql/de_anatomy--1.2.sql` full-install script, list
both in `DATA` in the `Makefile`, and bump `default_version` to `1.2`. Think
about why this function must **not** be marked `IMMUTABLE` or `PARALLEL SAFE`:
its result depends on which backend is executing it, so the planner must not
constant-fold it or run it in a parallel worker. Then extend
`test/sql/de_anatomy.sql`, regenerate `results/`, verify it, and promote it.

**(b) Delete `PG_MODULE_MAGIC` and read the error.**
Comment out the macro in `src/de_anatomy.c`, run `make lesson N=00`, and read the
failure carefully. You should see the server refuse the library rather than
crash. Restore it afterwards. The point of the exercise is to learn what that
particular error message looks like, because you will see it again the first
time you upgrade a server without rebuilding your extensions.

**(c) Inspect the installed extension.**
Run `make psql`, then:

```sql
CREATE EXTENSION de_anatomy;
\dx+ de_anatomy
```

`\dx+` lists the objects that belong to the extension. Compare that list against
the `pg_depend` query in the test, which counts the same relationship from the
catalog side: two objects, each with `deptype = 'e'` ("extension member"). That
dependency is precisely what allows `DROP EXTENSION` to remove every function it
created without you naming any of them.
