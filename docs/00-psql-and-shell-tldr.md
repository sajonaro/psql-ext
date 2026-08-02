# psql and shell TL;DR

Everything in this course runs inside one container (`psql-ext-pg`, PostgreSQL
17.10 on Debian). Every command below was executed in this environment.

## Getting in

| Command | What it gives you |
|---|---|
| `make up` | Starts PostgreSQL and blocks until it accepts connections |
| `make psql` | Interactive psql on the `lessons` database |
| `make shell` | Interactive bash inside the container, at `/work` |
| `make down` | Stops it (the data volume survives) |

`make psql` and `make shell` are thin wrappers:

```console
$ make -n psql
docker compose exec pg env PGUSER=postgres PGHOST=/var/run/postgresql PGDATABASE=lessons psql
$ make -n shell
docker compose exec pg bash
```

The three variables are not optional. The TCP listener wants a password; the
**Unix socket** at `/var/run/postgresql` uses `trust`, so `PGHOST` pointing at
the socket directory is what makes the passwordless connection work.
`PGUSER=postgres` gets superuser (required to `CREATE EXTENSION` a C extension),
and `PGDATABASE=lessons` is the course database.

For scripts, add `-T` (no TTY) and `-X`. Everything below abbreviates that as
`PSQL`. Make it a **function**, not an alias: bash expands aliases only in
interactive shells, so an alias here works when you paste it into a terminal and
fails with `PSQL: command not found` the moment the same lines are run as a
script.

```bash
PSQL() { docker compose exec -T pg env PGUSER=postgres PGHOST=/var/run/postgresql PGDATABASE=lessons psql -X "$@"; }
```

The repo is bind-mounted at `/work`, so a file you edit on the host is
immediately runnable: `PSQL -f /work/scratch.sql`.

## Meta-commands that matter for extension work

| Command | What it answers |
|---|---|
| `\dx` | Which extensions are installed here, at what version |
| `\dx+ NAME` | Every object this extension owns (the `pg_depend` view, formatted) |
| `\df PATTERN` | Function signatures, and `func` vs `agg` vs `window` |
| `\da PATTERN` | Which aggregates exist |
| `\dT PATTERN` | Which types exist |
| `\do NAME LTYPE RTYPE` | Operators for a type pair — always give both types, or you get 59 rows of built-ins |
| `\d+ TABLE` | Columns, storage/TOAST strategy, indexes, access method |
| `\timing` | Per-statement client-side timing (round trip, not `EXPLAIN`'s `Execution Time`) |
| `\x` | Expanded, row-per-line output; `\x auto` switches per result |
| `\?` | All 147 lines of meta-command help |
| `\h SQL` | Syntax for one SQL statement |

`\dx` shows only what is *installed* in this database. `pg_available_extensions`
lists every `.control` file **on disk**, installed or not — 51 rows here, almost
all of them `contrib`. The interesting half is the difference: filter with
`WHERE installed_version IS NULL` to see what `make lesson N=..` has put on disk
that nobody has `CREATE EXTENSION`'d yet.

**`\e` does not work in this image.** It opens the query buffer in `$EDITOR`, and
this container ships no editor at all (`sensible-editor` reports `editor: not
found`, `nano-tiny: not found`, `vi: not found`). Edit the `.sql` file on the
host and re-run `\i /work/path/to/file.sql`.

## Reading a plan

First the setup, so the plan below is one you can reproduce rather than one you
have to take on faith. It uses the `semver` type, so run `make lesson N=05`
first:

```sql
CREATE EXTENSION IF NOT EXISTS de_semver;
CREATE TABLE tldr_release AS
SELECT 'pkg-' || (g % 50) AS pkg, ((g % 10)||'.'||(g % 20)||'.0')::semver AS version
FROM generate_series(1, 50000) g;
CREATE INDEX tldr_release_version_idx ON tldr_release (version);
ANALYZE tldr_release;
```

```console
$ PSQL -c "EXPLAIN (ANALYZE, BUFFERS) SELECT pkg, count(*) FROM tldr_release WHERE version >= '9.0.0'::semver GROUP BY pkg;"
 HashAggregate  (cost=527.50..528.00 rows=50 width=14) (actual time=2.722..2.724 rows=5 loops=1)
   Group Key: pkg
   Batches: 1  Memory Usage: 24kB
   Buffers: shared hit=319 read=22
   ->  Bitmap Heap Scan on tldr_release  (cost=119.42..502.33 rows=5033 width=6) (actual time=0.391..1.470 rows=5000 loops=1)
         Recheck Cond: (version >= '9.0.0'::semver)
         Heap Blocks: exact=319
         Buffers: shared hit=319 read=22
         ->  Bitmap Index Scan on tldr_release_version_idx  (cost=0.00..118.16 rows=5033 width=0) (actual time=0.348..0.349 rows=5000 loops=1)
               Index Cond: (version >= '9.0.0'::semver)
               Buffers: shared read=22
 Planning:
   Buffers: shared hit=27 read=1 dirtied=1
 Planning Time: 0.236 ms
 Execution Time: 2.751 ms
```

Read `rows=` twice per node: the one in `(cost=...)` is the estimate, the one in
`(actual ...)` is the truth. Here the `HashAggregate` estimated 50 groups and
got 5 — a 10x miss that would pick a bad join strategy in a larger query. When
`loops` is greater than 1, every `actual` figure is a per-loop average, so
multiply before you panic. `Buffers: shared hit=319 read=22` means 319 8 kB pages
came from shared buffers and 22 from the OS: fast on the second run and slow on
the first is a `read` problem, not a plan problem — run it again and the same
plan reports `shared hit=341`, nothing read. And `Index Cond:` is what you
want for a custom type — it proves the planner pushed your operator into the
index; under `Filter:` instead means the operator class is not being matched.

```sql
DROP TABLE tldr_release;
```

## What did this extension create?

`\dx+` is a formatted wrapper over `pg_depend`. Write the query yourself when you
need to filter or join further:

```console
$ PSQL -c "
SELECT pg_describe_object(d.classid, d.objid, d.objsubid) AS object
FROM   pg_depend d
JOIN   pg_extension e ON e.oid = d.refobjid
WHERE  d.refclassid = 'pg_extension'::regclass
  AND  d.deptype = 'e'
  AND  e.extname = 'de_hll'
ORDER  BY 1;"
                   object
--------------------------------------------
 function de_approx_distinct(anyelement)
 function de_hll_combine(internal,internal)
 function de_hll_deserial(bytea,internal)
 function de_hll_final(internal)
 function de_hll_serial(internal)
 function de_hll_trans(internal,anyelement)
(6 rows)
```

`deptype = 'e'` is the "member of extension" dependency — the flag that makes
`DROP EXTENSION` cascade correctly.

## Where things live in the container

| What | Path | How to ask |
|---|---|---|
| `.so` shared libraries (`$libdir`) | `/usr/lib/postgresql/17/lib` | `pg_config --pkglibdir` |
| `.control` + SQL scripts | `/usr/share/postgresql/17/extension` | `pg_config --sharedir` + `/extension` |
| Data directory | `/var/lib/postgresql/data` | `SHOW data_directory` |
| Repo (bind mount) | `/work` | `docker-compose.yml` |
| Server log | container stdout | `docker compose logs pg` |

Those first two directories are the entire install footprint of a PGXS
`make install`. There is **no log file**: `logging_collector` is off and
`log_destination` is `stderr`, so `log_directory` is set but unused and the
postmaster writes to the container's stdout. Run `docker compose logs -f pg` in a
second terminal while you develop — `DETAIL:` lines, `STATEMENT:` context and
crash messages (`server process ... was terminated by signal 11`) appear only
there.

## Settings worth setting

| Setting | Why |
|---|---|
| `psql -X` | Skip `~/.psqlrc`. `pg_regress` compares output byte-for-byte, so a stray `\timing on` would fail every test |
| `\set ON_ERROR_STOP on` | Stop at the first error *and* exit non-zero, which is what makes a shell script notice |
| `\pset null '(null)'` | Tell an SQL NULL apart from an empty string — `extconfig` and `probin` are frequently NULL |
