# 02 — Where PostgreSQL Lets You In

[`01-architecture.md`](01-architecture.md) describes the machine. This is the map
of the doors it deliberately leaves open — and, in the second half, the walls
with no door. If you are evaluating an idea, read the second half first.

> Every checkable fact here was verified against this repository's PostgreSQL
> 17.10 container.

---

## 1. Extensibility is not one mechanism, it is three

They have different costs and blast radii, and knowing which one you need is
most of the design work.

**1. Register an object in the catalog.** You declare a C function with
`CREATE FUNCTION ... LANGUAGE C` and the server records a `pg_proc` row pointing
at your library, `dlopen()`ed lazily, per backend, on first call. Nothing is
preloaded, no restart happens. Blast radius: whoever calls your function.
**All six lessons live here**, on purpose.

**2. Implement a pluggable engine.** You fill in one of a handful of
struct-of-function-pointers APIs and register a handler; the server then drives
it as a first-class citizen — the planner costs your index, the executor pulls
tuples from your table AM. Blast radius: whatever objects use it. Cost: high.

**3. Chain a hook.** PostgreSQL exports global function pointers, initialized to
`NULL`. If yours is non-`NULL` the server calls it instead of (or around) the
built-in behavior. Blast radius: **every query in the cluster**. Your library
must usually be in `shared_preload_libraries`, a `postmaster`-context GUC — so, a
restart:

```
$ psql -c "SET shared_preload_libraries = 'auto_explain';"
ERROR:  parameter "shared_preload_libraries" cannot be changed without restarting the server
```

---

## 2. The map

![Extension map](extension-map.svg)

Green is mechanism 1 (catalog objects), blue mechanism 2 (pluggable engines),
amber mechanism 3 (hooks). The dark red group at the top is startup — the only
time space can be reserved in the *main* shared-memory segment and static
background workers registered.

---

## 3. Catalog-registered objects

No hooks, no preloading, no restart. Start here, usually stop here.

| What | When you'd reach for it | Lesson |
|---|---|---|
| **Scalar function** | The same logic must run in an index, a `WHERE` clause and your ETL. | [00](../lessons/00-anatomy/), [01](../lessons/01-scalar-functions/) |
| **Set-returning function** | One input row fans out into many, server-side. | [02](../lessons/02-set-returning/) |
| **Aggregate** | Per-group computation where the data is; bounded-memory sketches. | [03](../lessons/03-aggregates/), [04](../lessons/04-approx-distinct/) |
| **Data type** | `text` sorts it wrong: `'1.10.0'` must exceed `'1.9.0'`. | [05](../lessons/05-custom-type/) |
| **Operator** | Semantics that read like SQL, with commutator/negator so the planner can flip operands. | [05](../lessons/05-custom-type/) |
| **Operator class** | Makes your type indexable: teaches btree the 3-way compare. | [05](../lessons/05-custom-type/) |
| **Cast** | Clients keep sending `text` while storage becomes your type. | |
| **Event trigger** | React to *DDL*, which regular triggers cannot see. | |
| **Custom GUC** | A knob settable per session and visible in `pg_settings`. | |

Window functions, procedures, collations and text-search dictionaries register
the same way.

---

## 4. Pluggable engines

Each is a struct of function pointers plus a handler returning it: not
intercepting PostgreSQL, but supplying a component it knows how to drive.

| Engine | When you'd reach for it | Cost |
|---|---|---|
| **Index AM** | The *search structure* is new (`bloom`). If only the *type* is new, write an opclass instead — GiST/GIN/BRIN are frameworks; `pg_trgm` gets indexed `LIKE '%foo%'` from two opclasses. | `IndexAmRoutine`: 23 callbacks |
| **Table AM** | You are writing a storage engine — the real examples are columnar (Citus `columnar`, Hydra). A wrong visibility decision is silent corruption. | `TableAmRoutine`: 45 callbacks, almost none optional |
| **FDW** | An external source should be `JOIN`-able as a table (`postgres_fdw`, `file_fdw`). Only as good as its pushdown: a hand-written FDW over an HTTP API typically pushes nothing and filters locally. | `FdwRoutine`: 45 slots, 7 required to read |
| **PL handler** | You are embedding a whole runtime; anything smaller is cheaper as a C function. | One function, runs a `pg_proc` body |
| **Output plugin** | Committed changes, in order, **at least once**, no polling — CDC. `pgoutput` and `test_decoding` ship here, `wal2json` is the third-party favourite. | Begin/Change/Commit callbacks |
| **Custom scan** | The executor has no node for the plan shape you want; a hook and an engine at once. | `RegisterCustomScanMethods` plus a cost estimate |

**"At least once" is not a hedge.** A replication slot only advances to the LSN
the consumer has explicitly confirmed. Restart the walsender — a crash, a network
drop, a redeploy of the consumer — and decoding resumes from the slot's
`confirmed_flush_lsn`, so every change after that point is sent again. A CDC
consumer built on this must therefore be idempotent, or carry the LSN through to
its sink and deduplicate on it. Ordering and no-polling are exact; delivery count
is not.

The last facility is the **background worker** — a postmaster-supervised process,
so it runs when nobody is connected (`pg_cron`). Static registration needs
`shared_preload_libraries`.

---

## 5. Hooks

A hook is a global function pointer exported by the server, initialized to
`NULL` — no registry, no priorities, just a variable.

```c
static ProcessUtility_hook_type prev_hook = NULL;

static void
my_ProcessUtility(PlannedStmt *pstmt, /* ...seven more args... */)
{
    /* ... your work before ... */

    if (prev_hook)
        prev_hook(pstmt, /* ... */);
    else
        standard_ProcessUtility(pstmt, /* ... */);

    /* ... your work after ... */
}

void
_PG_init(void)
{
    prev_hook = ProcessUtility_hook;
    ProcessUtility_hook = my_ProcessUtility;
}
```

**The rule: always call through** — to the previous hook, or to the `standard_*`
implementation if there is none. Forget, and you have silently disabled every
extension loaded before you in `shared_preload_libraries`, with no error, found
months later as an audit log with missing entries. Order in that list is
therefore semantics: it is processed left to right.

| Hook | Stage | What it lets you do |
|---|---|---|
| `post_parse_analyze_hook` | analyze | See every analyzed `Query` tree — where fingerprinting happens. |
| `ProcessUtility_hook` | utility | Intercept, log or refuse DDL, `COPY`, `VACUUM`, `GRANT` — everything that is not a plain query. |
| `planner_hook` | plan | Wrap `standard_planner`, time it, or return your own plan. |
| `get_relation_info_hook` | plan | Change what the planner believes about a relation — hypothetical indexes. |
| `set_rel_pathlist_hook`, `set_join_pathlist_hook` | plan | Add or veto candidate paths; entry point for custom scans. |
| `ExecutorStart/Run/Finish/End_hook` | execute | Instrument or gate execution (`pg_stat_statements`, `auto_explain`). |
| `ClientAuthentication_hook` | connect | Refuse, delay or log each new connection (`auth_delay`). |
| `shmem_request_hook`, `shmem_startup_hook` | startup | **PG 15+**: the only legal place to call `RequestAddinShmemSpace()` and carve up the result. |

The full list is longer and undocumented;
`grep -rn '_hook_type' $(pg_config --includedir-server)` lists them.

---

## What extensions cannot do

Nine walls, each of which has stopped a project.

### 1. You cannot install a C extension without filesystem access and superuser — which is why managed clouds have an allowlist

A `.so` must land in `pg_config --pkglibdir` (`/usr/lib/postgresql/17/lib`) and a
`.control` file in the `extension` subdirectory of `pg_config --sharedir`
(`/usr/share/postgresql/17/extension` — there are no `.control` files in the
sharedir itself); untrusted extensions then need superuser:

```
$ psql -c "CREATE ROLE de_demo LOGIN;"
CREATE ROLE
$ psql -U de_demo -c "CREATE EXTENSION bloom;"
ERROR:  permission denied to create extension "bloom"
HINT:  Must be superuser to create this extension.
$ psql -U de_demo -c "LOAD 'auto_explain';"
ERROR:  access to library "auto_explain" is not allowed
```

**Why.** A shared library runs as the server's OS user with no sandbox, so
loading arbitrary C is equivalent to a shell. Managed providers therefore expose
neither that filesystem nor real superuser, only a vetted **allowlist**.

**Instead:** read the provider's list before designing anything; stay in
SQL/PL/pgSQL; or run PostgreSQL yourself.

### 2. You cannot change SQL syntax

```
$ psql -c "CREATE MATERIALIZED CACHE foo AS SELECT 1;"
ERROR:  syntax error at or near "CACHE"
```

**Why.** The grammar is a Bison file compiled into the binary; that error comes
from the parser, before any extension code could run.

**Instead:** functions and operators *are* the extension mechanism for syntax —
why PostGIS reads like a spatial dialect, and why Lesson 05 makes
`WHERE version > '1.9.0'` mean semantic ordering.

### 3. You cannot add a transaction isolation level or replace MVCC

```
$ psql -c "SET TRANSACTION ISOLATION LEVEL SNAPSHOT;"
ERROR:  syntax error at or near "SNAPSHOT"
```

**Why.** MVCC is not a module: tuple visibility, the snapshot manager, the XID
machinery and `VACUUM` are mutually dependent, and every AM and executor node
assumes their semantics. There is no seam to swap, and a partial replacement is
silent corruption, not an error.

**Instead:** explicit locking (`FOR UPDATE`, advisory locks); `SERIALIZABLE`,
usually what people actually want and already there; or `FOR UPDATE SKIP LOCKED`
in the application.

### 4. You cannot change the on-disk page format or the tuple header

Pages are a fixed 8 kB with a 24-byte header, and every heap tuple carries a
header of at least 23 bytes rounded up to 24 before a byte of your data:

```
$ psql -c "SELECT name, setting, context FROM pg_settings WHERE name IN ('block_size','wal_block_size');"
      name      | setting | context
----------------+---------+----------
 block_size     | 8192    | internal
 wal_block_size | 8192    | internal
```

`context = internal` means fixed at `configure` time: changing it means
rebuilding the server *and* re-`initdb`ing.

**Why.** The buffer manager, WAL replay, the visibility map, every index AM and
`pg_upgrade` assume this layout, and `xmin`/`xmax` in the tuple header *are* MVCC
(limit 3). A table AM stores tuples however you like but does not change the
`heap` layout or the need to implement visibility yourself.

**Instead:** column compression (`lz4`/`pglz`), column ordering to cut alignment
padding, or partitioning.

### 5. You cannot make the planner consider a plan shape it has no node for

**Why.** The executor's node types are an enum compiled into the server, and
path generation, costing, `EXPLAIN` output and execution are switch statements
over it. A node type it does not contain cannot be built, costed or run — hence
no registering a new join algorithm.

**Instead:** the planner hooks above re-cost or veto *existing* path types; a
**custom scan provider** is the only genuine answer.

### 6. You cannot safely use threads in a backend

One connection is one process with one thread — measurably:

```
$ for d in /proc/[0-9]*; do [ "$(cat $d/comm)" = postgres ] && \
      echo "pid=${d#/proc/} threads=$(ls $d/task | wc -l)"; done
pid=1 threads=1
pid=71 threads=1
```

**Why.** The backend's core machinery is process-global state with no locking.
`palloc` allocates from `CurrentMemoryContext`, a global; `ereport(ERROR)`
`longjmp`s via a global exception stack, and a `longjmp` on the wrong thread's
stack is undefined behavior. Likewise the snapshot, the relcache, the locks.

**Instead:** mark the function `PARALLEL SAFE` and let PostgreSQL use worker
*processes* — what Lesson 04's `SERIALFUNC`/`DESERIALFUNC` pair enables — or a
background worker.

### 7. You cannot catch a crash

`ereport(ERROR)` unwinds via `longjmp` to the transaction boundary and the
session survives. A **segfault, corruption, abort or OOM kill** does not:
the postmaster sees a child die abnormally and, because it may have held a shared
buffer half-written, **terminates every other backend and reinitializes shared
memory**. Every connection drops, every uncommitted transaction is lost — the
same for a five-line function as for a table AM. **One process is the whole
cluster's fate.**

**Why.** Shared memory has no transactional protection: once a process may have
left it inconsistent, the only safe assumption is that it did.

**Instead:** `ereport(ERROR)` is the correct way to fail — never `abort()`, check
`PG_ARGISNULL` and every length; use `PG_TRY`/`PG_CATCH` for non-`palloc`ed
cleanup; develop against a throwaway cluster.

### 8. You cannot grow the *main* shared-memory segment after startup

Taking space out of that segment requires being in `shared_preload_libraries`,
calling `RequestAddinShmemSpace(size)` from `shmem_request_hook`, then carving up
the result in `shmem_startup_hook`.

**Why.** The main segment is one fixed-size region created before the postmaster
forks, and every backend inherits the same mapping at the same address; one
growing it later would have memory the others cannot address.

**But this is not the same as "no shared memory after startup."** PostgreSQL 17
ships a **DSM registry** — one function, in
`$(pg_config --includedir-server)/storage/dsm_registry.h`:

```c
extern void *GetNamedDSMSegment(const char *name, size_t size,
                                void (*init_callback) (void *ptr),
                                bool *found);
```

The first backend to call it creates a *dynamic* shared memory segment of `size`
bytes under `name` and runs `init_callback` once on the fresh memory; every later
caller, in any backend, gets a pointer to that same segment back with
`found = true`. It takes no preloading, no `shmem_request_hook` and no restart, so
an extension installed with plain `CREATE EXTENSION` or pulled in by `LOAD` can
use it. The limits are real but narrower than the wall above. `size` is fixed by
whoever creates the segment first, so it cannot grow either; the segment does not
exist until some backend asks for it, so it is no use for state that must be
populated before any session connects; and like every dynamic shared memory
segment it is mapped wherever each backend's address space has room, so what you
store inside it must be offsets, never pointers.

**Instead:** `GetNamedDSMSegment()` for shared state an ordinary, non-preloaded
extension needs; reserve up front with the size as a GUC, as `pg_stat_statements`
does, when the state must exist before any backend asks; dynamic shared memory
per operation, as parallel query does; or **a regular table** — shared state with
transactions and durability, no restart.

### 9. You cannot load a `.so` across major versions

`PG_MODULE_MAGIC` bakes the major version, `FUNC_MAX_ARGS`, `INDEX_MAX_KEYS` and
`NAMEDATALEN` into every extension library. The server reads it after `dlopen()`
and refuses any mismatch — or its absence:

```
$ psql -c "LOAD '/lib/x86_64-linux-gnu/libz.so.1';"
ERROR:  incompatible library "/lib/x86_64-linux-gnu/libz.so.1": missing magic block
HINT:  Extension libraries are required to use the PG_MODULE_MAGIC macro.
```

**Why.** Extensions link against server internals, not a stable ABI. Struct
layouts and signatures change between major versions, so a mismatched library
would misread memory rather than fail cleanly.

**Instead:** rebuild per major version (PGXS does this from the same `Makefile`
against a different `pg_config`), guard with `#if PG_VERSION_NUM >= 170000`, and
treat a major upgrade as a build step. Minor versions need no rebuild.

---

## Where the lessons land

All six lessons are mechanism 1 — the extension points you can use today, on a
server you may not own, without a restart.

| Lesson | Extension (`CREATE EXTENSION` name) | What it adds | Extension point |
|---|---|---|---|
| [00 — Anatomy](../lessons/00-anatomy/) | `de_anatomy` | `de_anatomy_hello()`, `de_anatomy_version()` | The packaging itself |
| [01 — Scalar functions](../lessons/01-scalar-functions/) | `de_normkey` | `de_normkey(text)` | Scalar C function |
| [02 — Set-returning functions](../lessons/02-set-returning/) | `de_split` | `de_split_line(text, text)` | Set-returning function |
| [03 — Aggregates](../lessons/03-aggregates/) | `de_profile` | `de_profile(anyelement)` | Aggregate, `internal` state |
| [04 — Approximate distinct](../lessons/04-approx-distinct/) | `de_hll` | `de_approx_distinct(anyelement)` | Aggregate, parallel-safe |
| [05 — Custom type](../lessons/05-custom-type/) | `de_semver` | `semver` | Type, operators, btree opclass |

All of it would work on a managed PostgreSQL — if you could get the `.so` onto
the box.
