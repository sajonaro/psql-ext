# How PostgreSQL Is Put Together

## Who this is for

You have used PostgreSQL for years — you write SQL, you read `EXPLAIN` output, you know what a bloated table feels like — but you have never opened the server's source tree. This document is the mental model you need before you write C that runs *inside* that server, because from Lesson 01 onward your code is no longer a client: it is a function the backend calls in its own process, with its own memory, in the middle of a transaction.

Every number and behaviour quoted below was checked against the PostgreSQL 17.10 server this course ships (`docker compose up`, then `make psql`). Where a value is a default, it is labelled as one.

## Process model

![Process model](process-model.svg)

PostgreSQL is a *multi-process* server, not a multi-threaded one. A single supervisor — the **postmaster** — owns the listening socket and does almost no real work. When a client connects, the postmaster `fork()`s a brand-new OS process, the **backend**, and hands the connection to it. That backend then does everything for that one session: parsing, planning, executing, holding locks, and running your extension's C functions. When the client disconnects, the process exits.

Two consequences fall straight out of that design. First, a connection is expensive — it is a process, with its own page tables and its own catalog caches, not a lightweight thread. That is the entire reason connection poolers such as PgBouncer exist, and the reason `max_connections` (100 by default here) is a number you tune rather than ignore. Second, because every backend attaches to the same shared memory segment, the postmaster cannot trust a backend that dies badly: if one backend segfaults, shared memory might be half-updated, so the postmaster kills every other backend and forces a cluster-wide restart and recovery. Your extension is C code running inside that blast radius. A stray pointer in Lesson 03 does not raise an exception; it takes the whole cluster down.

Alongside the backends the postmaster starts a small cast of **auxiliary processes**. On this server, `SELECT backend_type, count(*) FROM pg_stat_activity GROUP BY 1` reports exactly five of them plus the client backend:

```
         backend_type         | count
------------------------------+-------
 autovacuum launcher          |     1
 background writer            |     1
 checkpointer                 |     1
 client backend               |     1
 logical replication launcher |     1
 walwriter                    |     1
```

The **background writer** trickles dirty pages out of the buffer cache so that backends rarely have to write a page themselves before they can reuse a buffer. The **checkpointer** periodically writes every dirty page and records a redo point, which is what bounds crash-recovery time. The **walwriter** flushes the write-ahead log buffer in the background so that most commits find their WAL already on its way to disk. The **autovacuum launcher** spawns short-lived worker processes that reclaim dead tuples and refresh planner statistics. The **logical replication launcher** starts subscription workers when logical replication is configured. A few more processes appear only when you ask for them — walsender and walreceiver for streaming replication, an archiver when `archive_mode` is on, a startup process during recovery.

Notice what is *not* in that list: there is no stats collector. Older architecture write-ups still name one, but since PostgreSQL 15 the cumulative statistics system lives in shared memory rather than in a separate process, and PostgreSQL 17 exposes checkpointer activity through its own view, `pg_stat_checkpointer`.

Finally, a backend can fork helpers of its own. When the planner chooses a parallel plan, the backend requests **parallel workers**, each a full process, and they return tuples to the leader through shared-memory queues:

```
 Finalize Aggregate
   ->  Gather
         Workers Planned: 2
         ->  Partial Aggregate
               ->  Parallel Seq Scan on big
```

Because those workers are separate processes, nothing in a worker's private address space can be shared with the leader by pointer — it has to be serialised through shared memory. The primary consequence for aggregates is that one is only eligible for a partial/finalize split if it supplies a `COMBINEFUNC`, which merges two partial transition states into one. When the transition state has type `internal` — a bare C pointer, meaningless in another process — that is not enough on its own, and `SERIALFUNC`/`DESERIALFUNC` become an *additional* requirement, because the state has to be flattened to `bytea` to cross the process boundary at all. Lesson 03's aggregate has a correct `COMBINEFUNC` and is still refused a partial plan for exactly that reason; Lesson 04 adds the missing `SERIALFUNC`/`DESERIALFUNC` pair and watches the plan change.

## Memory

![Memory](memory-layout.svg)

There are two kinds of memory in a PostgreSQL server, and the distinction matters more to an extension author than to anyone else.

**Shared memory** is dominated by one *main* region, mapped by every process, sized before the postmaster forks and unable to grow afterwards. Its largest tenant is `shared_buffers`, the cache of 8 KB pages that all backends read and write — 128 MB by default on this build (`shared_buffers = 16384` in units of 8 kB). It also holds `wal_buffers` (4 MB here, auto-derived from `shared_buffers`), the lock table and predicate lock table, the process array that snapshots and transaction state are built from, and the cumulative statistics mentioned above. Space in *that* region must be requested at load time from `shared_preload_libraries`, because once the server is running there is no more of it to hand out. An extension that needs shared state but does not need it at startup has another option since PostgreSQL 17: `GetNamedDSMSegment()` from `storage/dsm_registry.h` creates or attaches a named *dynamic* shared memory segment on first use, with no preloading and no restart. [`02-extension-points.md`](02-extension-points.md) covers what that does and does not buy you.

**Backend-local memory** is private to one process. `work_mem` — 4 MB by default here — is the budget *per sort or hash node in a plan*, not per query: a plan with three hash joins and a sort can use four times that much, and a parallel plan multiplies it again per worker. `maintenance_work_mem` (64 MB by default) is the larger budget given to `VACUUM` and `CREATE INDEX`.

Inside a backend, allocation does not go through bare `malloc`. PostgreSQL uses a tree of **memory contexts**, and `palloc` allocates from whatever context is currently selected as `CurrentMemoryContext`. Contexts are freed or reset *as a unit*: when a query finishes, its `PortalContext` is destroyed and every allocation made beneath it disappears at once. Some contexts are far shorter-lived than that — the per-tuple expression context is reset after every single row.

State the rule plainly, because it is the single most important thing to internalise before writing extension C: **you almost never call `pfree`, and the classic bug is putting long-lived state in a short-lived context.** If a set-returning function stashes its cursor in the per-tuple context, it is reading freed memory on the second row. If an aggregate's transition state is allocated in the per-tuple context instead of the aggregate context, it is corrupted before the scan ends. Lessons 02 and 03 exist largely to make that failure mode concrete.

## The query pipeline

![Query pipeline](query-pipeline.svg)

A statement travels through five stages: **parse, analyze, rewrite, plan, execute**. Those five names are used consistently in this course and in `02-extension-points.md`.

**Parse** applies the SQL grammar to the raw text and produces a parse tree. It consults no catalogs at all, which is why a grammatical mistake is caught here and reported as a syntax error:

```
=# SELECT FROM WHERE;
ERROR:  syntax error at or near "WHERE"
```

**Analyze** resolves that parse tree against the system catalogs — table names into OIDs, column names into attribute numbers, function calls into specific `pg_proc` entries — and produces a `Query` tree. A statement that is grammatically perfect but refers to something that does not exist fails at this stage, with a different class of error:

```
=# SELECT * FROM no_such_table;
ERROR:  relation "no_such_table" does not exist
```

**Rewrite** applies rules from `pg_rewrite`, the most common of which is view expansion. Selecting from a view is not a runtime indirection; the view's definition is substituted into the query tree before the planner ever sees it, which is why `EXPLAIN SELECT id FROM big_a` on a view over `big` plans as `Seq Scan on big` with the view's `WHERE` clause inlined as a filter.

**Plan** is the cost-based optimizer. It enumerates candidate *paths* for each relation and join — sequential scan, index scan, nested loop, hash join, merge join — costs each one using the statistics in `pg_statistic` gathered by `ANALYZE`, and keeps the cheapest, emitting a `PlannedStmt`. Extension types that want index support have to teach this stage how to cost them, which is what an operator class is for.

**Execute** walks the resulting tree of plan nodes. The critical property is that it is *demand-driven*: each node pulls one tuple at a time from its children, rather than materialising an intermediate result and passing it on. That is why a `LIMIT` genuinely stops the scan underneath it:

```
 Limit (actual rows=3 loops=1)
   ->  Seq Scan on big (actual rows=3 loops=1)
```

The scan produced three rows out of two hundred thousand, because nobody asked it for a fourth.

## Storage and MVCC

Everything on disk is made of **8 KB pages** (`block_size = 8192`, fixed at compile time). A heap page holds a header, an array of line pointers, and tuples growing in from the end. Each tuple carries a 23-byte header, and two fields in that header do all the work of concurrency control: **`xmin`**, the transaction that created this version, and **`xmax`**, the transaction that deleted or superseded it.

PostgreSQL never updates a row in place. An `UPDATE` writes a *new* tuple version and stamps the old one's `xmax` with the updating transaction. Watch it happen on a two-row table:

```
=# SELECT xmin, xmax, ctid, id FROM mvcc_demo ORDER BY id;
 xmin | xmax | ctid  | id
------+------+-------+----
 1456 |    0 | (0,1) |  1
 1456 |    0 | (0,2) |  2

=# UPDATE mvcc_demo SET v='c' WHERE id = 1;
=# SELECT xmin, xmax, ctid, id FROM mvcc_demo ORDER BY id;
 xmin | xmax | ctid  | id
------+------+-------+----
 1457 |    0 | (0,3) |  1
 1456 |    0 | (0,2) |  2
```

Row 1 moved from line pointer 1 to line pointer 3 and acquired a new `xmin`. The old version is still on the page — `pageinspect` shows it, now with `t_xmax = 1457` and a forward pointer to its successor:

```
 lp | t_xmin | t_xmax | t_ctid | hot_updated
----+--------+--------+--------+-------------
  1 |   1456 |   1457 | (0,3)  | t
  2 |   1456 |      0 | (0,2)  | f
  3 |   1457 |      0 | (0,3)  | f
```

A **snapshot** is what turns those numbers into visibility: it records which transactions had committed when your statement (or transaction, under `REPEATABLE READ`) began, and a tuple is visible to you if its `xmin` is committed-and-in-your-past and its `xmax` is not. Readers therefore never block writers and writers never block readers — at the price of leaving dead versions behind. **`VACUUM`** is what reclaims them; after vacuuming the table above, line pointer 1 is truncated to zero length and its space becomes reusable. When vacuum cannot keep up with the churn, those dead versions accumulate and the table bloats.

Large values get one more layer. A tuple must fit on a page, so when a row grows past the TOAST threshold PostgreSQL compresses variable-length attributes (with `pglz` by default) and, if that is not enough, moves them out of line into a companion TOAST table. The threshold is often quoted as "about 2 KB"; measured on this server, with compression disabled so only the out-of-line decision applies, a `text` value of 2000 bytes stays inline and 2001 bytes goes out of line — the underlying limit is a total tuple size of 2032 bytes, roughly a quarter of a page.

This is not trivia for extension authors. It means the `text` or `bytea` datum handed to your C function may be compressed, may be a pointer to a TOAST table, or may carry a 1-byte "short" header instead of the usual 4-byte one. That is precisely why argument macros come in `_PP` variants — but not for the reason usually given. **Both** families detoast; in `fmgr.h`, `DatumGetTextPP` is `PG_DETOAST_DATUM_PACKED` and `DatumGetTextP` is `PG_DETOAST_DATUM`, and each of those expands an externally stored or compressed value. The difference is the *header*: `_P` additionally normalizes a 1-byte "short" header into the 4-byte form (copying to do it, which is why `fmgr.h` calls the `_P` forms "obsolescent" and says they exist to guarantee int alignment), while `_PP` hands the short header straight back. So `_P` is safe, merely slower. The real footgun is `_PP` *combined with* `VARDATA`/`VARSIZE`: both are hard-wired to the 4-byte layout (`varatt.h` defines them as `VARDATA_4B`/`VARSIZE_4B`), so against a short-header datum `VARDATA` starts reading three bytes past where the payload actually begins, and `VARSIZE` decodes a 4-byte length field out of the 1-byte header plus the first three bytes of your data — a length that has nothing to do with the value. Use `PG_GETARG_TEXT_PP` with `VARDATA_ANY`/`VARSIZE_ANY_EXHDR` — which is exactly how Lesson 01's code pairs them — or `PG_GETARG_TEXT_P` with `VARDATA`/`VARSIZE`. Getting this wrong produces garbage rather than a crash, which makes it worse.

## Durability

![Write path](write-path.svg)

The write-ahead log is the reason a crash does not cost you committed data. Before a modified page can be written to the heap, the record describing that modification must already be in the WAL — and before `COMMIT` returns to the client, the WAL up to that commit record must be flushed to durable storage (`fsync = on`, `synchronous_commit = on`, both defaults here). The data page itself may still be sitting dirty in `shared_buffers`, and usually is.

That inversion is the whole trick: the durable artifact is a small sequential append to a 16 MB segment file under `pg_wal/`, not a scattered set of random 8 KB page writes. The pages catch up lazily. The **checkpointer** is what makes them catch up: on a timer (`checkpoint_timeout = 5min`) or when WAL volume crosses `max_wal_size` (1 GB), it writes out every dirty buffer and records a redo point. After a crash, recovery starts from the last redo point and replays WAL forward, reconstructing every change that was flushed but not yet checkpointed. This server's `pg_stat_checkpointer` view reports both timed and requested checkpoints, so you can see which pressure is driving them.

The same WAL stream feeds replication. Physical replication ships raw WAL to a standby that replays it exactly as crash recovery would. **Logical decoding** instead reads the WAL through an output plugin and turns it back into row-level changes — inserts, updates, deletes with column values — which is what logical replication, and every change-data-capture tool built on PostgreSQL, consumes. It needs more information than physical replay does, which is why it is gated on a configuration change; on this server, whose `wal_level` is the default `replica`, asking for a logical slot fails outright:

```
=# SELECT pg_create_logical_replication_slot('probe','test_decoding');
ERROR:  logical decoding requires "wal_level" >= "logical"
```

An output plugin is itself a C extension, loaded into a walsender process — the same shared-library mechanism this course teaches, pointed at a different hook.

## Where to look in the source

When you want to go deeper, these are the directories under `src/backend` that repay reading first. (Directory names verified against this PostgreSQL 17 build.)

| Path | What lives there |
|---|---|
| `src/backend/tcop` | The "traffic cop" — `postgres.c` holds the main backend loop that drives a statement through all five stages. Start here. |
| `src/backend/parser` | Grammar (`gram.y`) and the analyze phase (`analyze.c`, `parse_*.c`). |
| `src/backend/rewrite` | Rule application and view expansion. |
| `src/backend/optimizer` | The planner, split into `path/` (candidate generation and costing), `plan/` (path to plan), `prep/`, `util/`, and `geqo/`. |
| `src/backend/executor` | Plan node implementations (`nodeSeqscan.c`, `nodeAgg.c`, `nodeFunctionscan.c`) and expression evaluation (`execExpr.c`, `execExprInterp.c`). |
| `src/backend/access/heap` | Heap tuples, MVCC visibility, HOT updates, TOAST. |
| `src/backend/access/nbtree` | The B-tree access method — the model to read before writing an operator class. |
| `src/backend/access/transam` | Transaction management, the WAL itself (`xlog.c`), and commit records. |
| `src/backend/utils/mmgr` | Memory contexts: `aset.c`, `mcxt.c`. Short, and worth reading in full. |
| `src/backend/utils/adt` | The built-in data types and their functions — the closest thing to a style guide for extension C. |
| `src/backend/utils/cache` | The catalog, relation, and syscache layers your code consults through `SearchSysCache`. |
| `src/backend/storage/ipc` | Shared memory setup, latches, and the shared-memory queues parallel workers use. |
| `src/backend/storage/buffer` | The buffer manager sitting behind `shared_buffers`. |
| `src/backend/postmaster` | The supervisor, the auxiliary processes, and the background worker API. |

## Next

You now have the map of the machine. [`02-extension-points.md`](02-extension-points.md) is the map of the doors: every place PostgreSQL admits user code, what each one is good for, and which lesson in this course walks through it.
