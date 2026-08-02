# PostgreSQL Extensions, in Six Steps

[![CI](https://github.com/sajonaro/psql-ext/actions/workflows/ci.yml/badge.svg)](https://github.com/sajonaro/psql-ext/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![PostgreSQL 17](https://img.shields.io/badge/postgresql-17-336791.svg)](https://www.postgresql.org/)

Six small PostgreSQL extensions written in C, each one teaching exactly one
mechanism, each one solving a problem you would actually hit in a data pipeline:
normalising join keys, exploding delimited ingest lines, profiling an unfamiliar
column, counting distinct users in a fixed 4 KB, sorting version strings
correctly. You read the C — the comments explain *why* the mechanism exists —
build it, and watch the planner's behaviour change underneath you.

## Nothing gets installed on your machine

You need **`docker`, `docker compose` and `make`**. That is the whole list.

The PostgreSQL 17 server, the C compiler, the server headers, PGXS and the
`pg_regress` test driver all live inside one image — deliberately the *same*
image, because a backend loads an extension by `dlopen()`ing a library out of its
own `$libdir`. Compiling where the server runs means `make install` puts the
`.so` exactly where the backend looks. The repository is bind-mounted at `/work`,
so you edit a `.c` file on the host and rebuild it in place.

## Quick start

```bash
make up            # build the image, start PostgreSQL 17, wait until healthy
make test          # build, install and test all six lessons
make lesson N=01   # build, install and test one lesson
make psql          # interactive psql on the `lessons` database
make shell         # interactive bash inside the container, at /work
make down          # stop (the data volume survives)
```

`make test` ends with:

```
ALL LESSONS PASS
```

Those six targets are the entire interface — one way to do each thing. To start
completely from scratch, including the data volume: `docker compose down -v`.

## Course map

![Course map](course-map.svg)

Suggested order: skim [`docs/00-psql-and-shell-tldr.md`](docs/00-psql-and-shell-tldr.md)
first so the tooling stops being in your way, read
[`docs/01-architecture.md`](docs/01-architecture.md), then work the lessons in
order. Lesson 05 branches off after 02 and can be taken any time after it.

## Lessons

| # | You build | You learn |
|---|---|---|
| [00](lessons/00-anatomy/README.md) | `de_anatomy` — the smallest extension that does something real | PGXS, the `.control` file, versioned SQL scripts, what `CREATE EXTENSION` actually runs |
| [01](lessons/01-scalar-functions/README.md) | `de_normkey(text) → text` — a stable dedup/join key | The V1 calling convention, `varlena` layout, palloc and memory contexts, why volatility labels matter |
| [02](lessons/02-set-returning/README.md) | `de_split_line(text, text) → SETOF (idx, val)` | Set-returning functions written **twice**: value-per-call vs. materialize, and when each is the right choice |
| [03](lessons/03-aggregates/README.md) | `de_profile(anyelement) → jsonb` — a one-pass column profile | `SFUNC`/`FINALFUNC`, `internal` transition state, the aggregate memory context — and why this aggregate refuses to parallelize |
| [04](lessons/04-approx-distinct/README.md) | `de_approx_distinct(anyelement) → bigint` — HyperLogLog in 4 KB | `SERIALFUNC`/`DESERIALFUNC`/`COMBINEFUNC`: the resolution of lesson 03's cliffhanger, verified against `EXPLAIN` |
| [05](lessons/05-custom-type/README.md) | `semver` — a 12-byte version type | I/O functions, operators, and the btree operator class that turns `WHERE v > '1.9.0'` into an Index Scan |

Each lesson README ends with a **Using this for real** section: a runnable
end-to-end scenario with real tables, not a toy `SELECT`.

## The three documents

| Document | What it is |
|---|---|
| [`docs/00-psql-and-shell-tldr.md`](docs/00-psql-and-shell-tldr.md) | **Read this first.** The interactive cheat sheet: `make psql` / `make shell`, the meta-commands that matter (`\dx`, `\df`, `\da`, `\do`, `\d+`, `\timing`), reading `EXPLAIN (ANALYZE, BUFFERS)`, where the server log and `$libdir` are. |
| [`docs/01-architecture.md`](docs/01-architecture.md) | How PostgreSQL is put together: the process model, memory contexts and shared buffers, the query pipeline from parse to executor, and the write path through WAL. Four diagrams. |
| [`docs/02-extension-points.md`](docs/02-extension-points.md) | Every place you are allowed to hook in, with "when you'd reach for it" — **and a major section on what extensions cannot do**: nine hard limits, each with the reason and the actual workaround. That section is the most useful page in the repo; it is what stops you spending a week on an impossible idea. |

## How a lesson is laid out

| Path | Job |
|---|---|
| `Makefile` | Fourteen lines of PGXS — nine of substance plus a three-line comment. (Lesson 00's is longer, because it explains every one of them.) It asks `pg_config` for every path and flag. |
| `<ext>.control` | Metadata `CREATE EXTENSION` reads: default version, which script to run. |
| `sql/<ext>--<ver>.sql` | SQL declarations binding SQL names to C symbols. |
| `src/<ext>.c` | The implementation, and the primary teaching artifact. |
| `test/sql/<ext>.sql` | `pg_regress` input. Assertions are written as a column named `ok`, almost always a boolean `t`. The exceptions are deliberate and labelled in place: lesson 00 aliases a text result as `ok`, and lesson 05 has one `f` that is the point of the assertion. |
| `test/expected/<ext>.out` | Byte-exact expected output. A diff here is a failure. |
| `README.md` | Concept → mechanism → code walk → real usage → exercises. |
| `*.d2` / `*.svg` | The lesson's diagram, source and render. |

## Diagrams

Diagram sources are the `.d2` files next to the document that uses them; the
rendered `.svg` files are committed, so nothing needs d2 installed to read this
repo. To re-render, install [d2](https://d2lang.com) and run it against a source
with `--layout=elk --theme=200 --pad=20`.

## Troubleshooting

| Symptom | Fix |
|---|---|
| `Bind for 0.0.0.0:5432 failed: port is already allocated` | Another PostgreSQL owns the port. Stop it, or change the published port in `docker-compose.yml` (`"5433:5432"`) and reconnect on 5433. |
| A lesson passed before your edit and fails now | `docker compose down -v && make up && make test` rebuilds the image and reinitialises the database from empty. |
| A test fails and you want to know *what* differed | `pg_regress` writes `lessons/NN-*/regression.diffs` (actual vs. expected) and the raw output to `lessons/NN-*/results/`. Both are gitignored. |
| `rm: cannot remove 'src/foo.o': Permission denied` | The compiler runs as `root` inside the container and the repository is bind-mounted, so every `*.o`, `*.so`, `*.bc` and `results/` directory a build produces is owned by `root` on the host. A non-root host user needs `sudo make -C lessons/NN-* clean`, or `sudo rm`, to delete them. |

## Further reading

- [Extending SQL](https://www.postgresql.org/docs/17/extend.html) — chapter 38, the reference for everything in lessons 00-05.
- [C-Language Functions](https://www.postgresql.org/docs/17/xfunc-c.html) — the V1 convention, `varlena`, and the rules lessons 01-02 live by.
- [Server Programming Interface](https://www.postgresql.org/docs/17/spi.html) — running SQL from inside your C function.
- [Writing a Foreign Data Wrapper](https://www.postgresql.org/docs/17/fdwhandler.html) — the obvious next step this course does not cover.
- [`src/tutorial/`](https://github.com/postgres/postgres/tree/master/src/tutorial) and [`contrib/`](https://github.com/postgres/postgres/tree/master/contrib) in the PostgreSQL source — the reference implementations. `contrib/hstore` and `contrib/citext` are custom types done properly; `contrib/postgres_fdw` is the real thing.
