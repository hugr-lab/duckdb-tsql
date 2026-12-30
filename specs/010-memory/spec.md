# Spec 010: the door's memory and speed, and the places for a platform's queue and metrics

- **Status**: implemented
- **Date**: 2026-12-26
- **Author**: hugr lab

## Summary

An answer or a request on its way through the door is held once and not five times, in memory that DuckDB allocates and counts, so that
`memory_limit` holds for it too, and it gets no slower by that. When there is no memory a client gets error 701 and keeps its connection.
A platform (duckdb-acl, which the door will be linked into) can put requests into its queue and read what the door does.

## Problem

### In flight

The live heap of a door (`heap`, macOS arm64, `memory_limit = '300MB'`), over its idle state, while clients have asked and do not read:

| Case | Live heap, MB | DuckDB knows of, MB |
| --- | --- | --- |
| 1 client, rows of 8 KB | 85 | 8 |
| 8 clients, rows of 8 KB | 653 | 65 |
| 8 clients, narrow rows | 115 | 1 |
| 1 client, one value of 100 MB | 613 | 0 |
| 100 idle connections | 12 | 0 |

By the place of the allocation:

| What | Rows of 8 KB, MB | A value of 100 MB, MB | Allocated by |
| --- | --- | --- | --- |
| the packets joined to be sent, `TdsLane::Send` | 16 | 128 | `std::vector` |
| the packets, `AppendTdsPackets` | 5 | 126 | `std::vector`, 4 KB each |
| encoded rows, `EncodeChunk` | 4 | 128 | `std::vector` |
| encrypted bytes and OpenSSL's buffer | 2.4 | 2.4 | `std::vector`, malloc |
| the rows DuckDB keeps for the reader, `BufferedData` | 49 | 128 | DuckDB's default allocator |
| the constant of the query's plan | | 100 | DuckDB |

So the door holds about 27 MB for a client that does not read, where 4 MB are the rows themselves. Nothing of it is known to DuckDB.

### Leaks

None was found. Nine scenarios, five rounds each, the live heap after every round: 200 logins, 2000 queries, 2000 errors, 2000 syntax errors,
answers left half read, requests of 2 MB, 100 thousand rows, connections cut before the login, calls with temporary tables. `leaks` finds
nothing, and eight of them end each round with the same heap. The ninth grows by 300 bytes for each `INSERT` into a temporary table that is
dropped afterwards; DuckDB without the door grows by the same.

### Memory that is free and not returned

On Linux the picture is another one. The build of the CI in a container, `memory_limit = '300MB'`, `anon` of the cgroup over the start:

| Moment | anon, MB | the same with one arena of glibc, MB |
| --- | --- | --- |
| 8 clients that do not read, third time | 975 | 792 |
| they have left | 747 | 442 |
| two values of 60 MB | 1486 | 1212 |
| they have left | 824 | 548 |
| 12 seconds of rest | 897 | 547 |

By then `duckdb_memory()` says 0. The process has three heaps: DuckDB's jemalloc; **a second jemalloc inside of the loadable extension**, which
`Allocator::DefaultAllocator()` means there and which DuckDB neither counts nor purges; and glibc's, where every `std::vector` goes and
whose arenas keep what was freed.

### Speed

A client that only receives bytes (TLS, packets of 4 KB, 4 threads, M4 Max), a throwaway build with packets written in place against today's.
MB/s, the best of two runs in opposite order; the machine was busy, so differences of a few percent mean nothing:

| | Narrow, 3 million rows | 16 numbers, 1 million | Rows of 8 KB | A value of 200 MB | Live heap of a client that does not read, MB |
| --- | --- | --- | --- | --- | --- |
| today: pieces of 4 MB, two copies | 1091 | 1711 | 2518 | 874 | 98 |
| in place, 64 KB, pieces of 4 MB | 1122 | 1723 | 2515 | 957 | 72 |
| in place, 64 KB, pieces of 1 MB | 1111 | 1772 | 2869 | 969 | 60 |
| in place, 64 KB, pieces of 256 KB | 1132 | 1668 | 2726 | 949 | 57 |
| in place, 256 KB, pieces of 1 MB | 1121 | 1789 | 2945 | 997 | 61 |

So less memory costs no speed. Of the last column about 57 MB are DuckDB's own.

## Design

### The sizes are settings

No size and no time below is fixed in the code (the owner, 2026-12-26). GLOBAL settings, which a door reads when it starts, as
`tsql_max_connections`; the table above is where the defaults come from:

| Setting | Default | What |
| --- | --- | --- |
| `tsql_answer_piece_size` | `'1MB'` | rows are encoded and sent in pieces of about this size, and what is not larger is never refused |
| `tsql_send_buffer_size` | `'64KB'` | packets are put together, encrypted and sent in blocks of this size, at least one packet |
| `tsql_max_request_size` | `'64MB'` | the largest request a client may send, fixed until now |

They take the sizes DuckDB takes for `memory_limit`. The times of the queue are the platform's and come with its answers.

### Packets are written in place

`TdsLane::Send` writes the header of a packet and its part of the encoded rows into one buffer of
`tsql_send_buffer_size`, encrypts it and sends it. The buffer
and the one for the encrypted bytes stay with the connection while an answer is sent. The vector
of packets and the joined copy go away, and OpenSSL never holds more than one block.
Within a block every packet is a TLS record of its own (spec 002). MARS frames go the same way, within the client's window.

### Everything the door allocates is counted by DuckDB

By the owner, 2026-12-26. All of it is counted in the buffer pool under the tag EXTENSION and seen in `duckdb_memory()` (`tds_memory.cpp`):

| What | How |
| --- | --- |
| a request being received or waiting, the packet being read, the block being sent, TLS's bytes in and out | `TdsBuffer`: DuckDB's allocator, counted by its capacity |
| rows that wait for their reader, and the copy of values that SQL Server has no type for | chunks made with an allocator that counts each allocation of a vector and of its strings |
| encoded rows | the buffer of mssql-extension's encoder, whose allocations are DuckDB's and counted as they are made; its size is estimated before |
| the text of a request, the login | counted by their size while they live |
| the calls of a request, the texts and the declarations of handles | counted by the size of the objects made of them: a call of 7 bytes takes hundreds |
| the 16 MB of scrypt, for a check of a password | an allocation of DuckDB's allocator: scrypt is the door's own (`tds_scrypt.cpp`), OpenSSL's takes its memory from malloc |

DuckDB copies the rows of a stream past its pool. The door submits a query with a `ResultFormat` of its own, `TdsChunkFormat`, that makes
the same chunks in counted memory; a result kept whole goes to DuckDB's buffer manager, and may go to disk. OpenSSL reads and writes the
door's buffers through a BIO of the door, without copies of its own, and gives its own ones back between requests
(`SSL_MODE_RELEASE_BUFFERS`).

Both sizes are known before anything is allocated (`TdsValueSize`). A chunk that waits is sized by what its flat copy takes: a value DuckDB
holds once and repeats is there for each row. A value without a type in SQL Server (a STRUCT, a list, an ENUM) is sized by the longest text it
may become; a chunk is converted in parts of about `tsql_answer_piece_size`, and a row beyond that is refused when there is no room for it.

The allocator and the pool are shared pointers of the database's configuration. A buffer holds them, not the database: it neither keeps a
closed database open nor is left without its allocator.

**What may be refused, and what may not.** `ReserveMemory` makes DuckDB drop its caches and fails when that is not enough.

- A request beyond its first packet, a value over `tsql_answer_piece_size`, the text of a handle and a chunk of rows that is to wait for its
  reader are refused then: error 701. The chunk ends the query, as any operator of DuckDB without memory does.
- A request of one packet, which may be a COMMIT, a piece of rows up to that size and the buffers to send it are counted all the same,
  without a refusal. So are the first `tsql_answer_piece_size` bytes of rows that wait for their reader: clients that do not read must not
  keep the others from signing in, a SET or a short answer. For the same reason the rows beyond them leave that much of the pool free: when it
  is full DuckDB runs nothing.

### One allocator

When it loads, the extension points its `Allocator::DefaultAllocatorReference()` to the allocator of the database, `DBConfig::default_allocator`.
What DuckDB's code inside of the extension allocates goes to DuckDB's heap then. duckdb-acl is about to do the same.

The code of jemalloc is still in the Linux binaries: the distribution links DuckDB's prebuilt static library, which has it, whatever
`ENABLE_JEMALLOC` says. After the load nothing of the door is allocated there.

### What DuckDB keeps for a reader

Its size is DuckDB's `max_streaming_buffer_size`, and what each of its threads holds beyond that. The door sets nothing by itself: an
administrator's setting holds for its connections too.

### Refusal

- Error 701, `There is insufficient system memory to run this query`. DuckDB's own out-of-memory error, 50000 today, becomes the same.
- A request that finds no memory is read to its end and dropped, and the connection stays.
- An answer that fails half way, for a large value or because the query itself ran out of memory, ends with the error, as today.
- A client that does not read costs one piece of rows and one buffer, and its query stands still, as today.

### For a platform

The contract (`tds_platform.hpp`) gets a new version. Each call has a default, so a door without a platform, or with one that does not care,
works as today and pays nothing.

**The queue.** A request of a client, a batch or a call as a whole, has one place from its beginning to the last row, the cancel or the error; the
statements in it take none.

- Before the request the door calls `Admit(ticket)`: READY, WAIT, or REFUSED with a reason for the client. The call does not block. After WAIT the
  platform calls `ticket.Wake()` from any thread, and the door asks again; it also asks by itself after the time that
  came with WAIT, since nothing tells the platform that the pool has room again.
- The door's own thread of the request waits, so a cancel by the client, the end of the session and the stop of the door end the wait.
- `Leave(ticket)` comes exactly once for every ticket that `Admit` saw, however it ended: after WAIT, after REFUSED, or after READY when the
  request is over. It comes before `EndUse`.
- What a client's library asks for outside of T-SQL takes no place: BEGIN, COMMIT, ROLLBACK, `sp_reset_connection`, `sp_unprepare`. A request
  that brings a reset and is refused or cancelled in the queue resets all the same, since the client takes it for done.
- A ticket tells the kind of the request, whether a transaction is open, and whether another request of the same session has a place already. With
  MARS a second one must not wait for the first, which waits for its reader; when the first gets its place, the door asks for the second again.
  What a session may use (`operator_memory_limit`) the platform reads from its connection. Order, priorities, the time limit and all numbers are the platform's.
- A refusal ends the request with error 40501, class 17, and the platform's reason: Azure's number for a busy service, after which libraries try
  again. It ends neither the connection nor the open transaction. What a platform throws is a refusal too, but its text goes to the log only.
- `ticket.YieldPlace(patience)`: the platform asks for the place of an answer its client does not read. The door interrupts the query and ends the
  answer with error 50000, as when the query fails half way; if the client still reads nothing for the time given, it is disconnected. The door looks five
  times a second. A value that is on its way is sent to its end first, since TDS cannot break one off.

**The metrics.**

- `EndUse` gets what the request was: rows, bytes in and out, the time to the first row without that in the queue (spec 013), the time in the
  queue, the time the client did not read,
  the outcome (complete, cancelled, yielded, refused, failed), the number of the error and its class. Never its text, which may hold values.
  Bytes are those of the messages, without the headers of packets and the last token, which leaves after `EndUse`.
- While it runs, by its ticket: the bytes held for it, and how long its answer has been waiting for the client to read, 0 when it does not wait.
- A snapshot of a door, which the platform reads when it wants to (`DoorStarts` gives it the door; it may keep it after the end): the address;
  now - connections, requests that run and that wait, bytes held;
  since the start - connections, requests by outcome, rows, bytes in and out, refusals for memory and by the queue, failed logins.
  `tsql_doors()` shows the same as a table, a row for each door, with a platform or without. It cannot be called through a door.
- The counters are atomics that change once for a piece of rows, never for a row.

**Memory.** Nothing of the door's has to be parked: a client that does not read costs one piece. What a query takes, its scan above all, only the
queue can bound.

**Linked into duckdb-acl** (the owner, 2026-12-26). Spec 002 has the door in an extension of its own, and the contract works through the object
cache of the database. Nothing here depends on which of the two it is: the contract stays the only way between them, also inside one binary. How the
sources are linked, and what happens when `tsql` is loaded beside such an acl, is a spec of its own.

### The end of the database

A buffer holds the allocator and the pool, so it may be freed after the database. Asking for more needs the database: `TdsReferences` counts
that moment as it counts the door's DuckDB connections, and when the database is gone the client is disconnected.

## Enforcement & security

A client that has signed in can no longer take many times `memory_limit` by asking and not reading. Before the login a client can send a
login packet only, which is limited to 128 KB. The message of 701 names no sizes and no other clients.

## Testing

- A door test for each case of the first table, by the counter of the pool: what the door holds for a client that does not read stays under two
  pieces and two blocks, and for a value of n MB under 1.3 n. With other sizes set, those hold.
- After every case the pool's counter is back at zero.
- Under a small limit: an answer or error 701, and the next query of the same connection works.
- A database closed while a request is half received, while an answer waits for its reader, and after a refusal; under ASan and TSan too.
- By hand on Linux, before and after: `anon` against `duckdb_memory()` as in the last table, since macOS has no second allocator.
- The speed as in the table above, before and after each step: no case may get slower by more than the noise of the run.
- A platform in the door test that lets a request wait, wakes it, refuses it; a cancel, a stop and a closed database while it waits; the numbers
  of `EndUse` and of the snapshot against what the test did.

## Steps

1. The settings, packets in place, one allocator in the process. **Built.** Measured against the build before it, both doors at once and in turns:
   the four answers of the speed table from 2% slower to 6% faster, `SELECT 1` the same; a client that does not read rows of 8 KB costs 59 MB in
   place of 99, a value of 100 MB 428 in place of 1188. MARS was not measured for speed.
2. Everything counted, error 701, the end of the database. **Built.** The live heap on macOS against `duckdb_memory()`: a client that does not
   read rows of 8 KB 58.6 MB and 57.3, in place of 85 and 8 before; a value of 100 MB 356 and 228, where 128 are the constant in DuckDB's
   plan. Against step 1 the four answers of the speed table are 2 to 13% faster, `SELECT 1` the same, from one client and from 60 at once.
   MARS was not measured for speed. On Linux, as in the table of memory that is not returned:

   | Moment | anon, MB | with one arena of glibc, MB | `duckdb_memory()`, MB |
   | --- | --- | --- | --- |
   | 8 clients that do not read, up to 3 of them refused | 427 to 515 | 290 to 308 | 256 to 280 |
   | they have left | 316 to 502 | 161 to 281 | 0 |
   | two values of 60 MB | 776 to 979 | 549 to 710 | 248 |
   | they have left | 234 to 416 | 4 to 182 | 0 |
   | 12 seconds of rest | 416 | 208 | 0 |
3. The contract, version 3: the queue and the metrics. **Built.** Against step 2, both doors in turns: the four answers of the speed table within
   2%, `SELECT 1` from one client between 2% slower and 3% faster, from 60 at once about 1% slower, which is the
   noise of six runs. MARS was not measured for speed.

## Known differences

- **On Linux the process still keeps what was freed.** By its memory map after the clients left: some 200 MB in 68 arenas of glibc, which are gone
  with one arena, and 140 to 280 MB in mappings that are not glibc's arenas, by all signs the heap of DuckDB itself. The encoded rows went to
  glibc's too until mssql-extension's encoder took a buffer of DuckDB's allocator (2026-12-27). That changed what is counted and refused, not what
  the process keeps: both builds side by side differ by no more than two rounds of one build do. `MALLOC_ARENA_MAX=1` for the process makes it less.
- **A sign-in left 16 MB on Linux until 2026-12-27.** scrypt ran on the thread of each connection, and glibc kept its memory in the arena of that
  thread: 96 sign-ins took the process from 90 MB to 1220, and it stayed there. The hash now runs on up to four threads that stay, and the same
  leaves 230 to 295. Thirty seconds of mixed load at `memory_limit = '1GB'` peaked at 832 MB in place of 2158 and left 405 in place of 1873. The
  hash took its memory from malloc then, where four at once were 64 MB that DuckDB did not see; since the same day it is DuckDB's (`tds_scrypt.cpp`),
  and what malloc has given out under that load fell from 90-110 MB to 24-50. With a platform its own check of a password runs where it did.
- **Parsing is not counted.** DuckDB's parser allocates through DuckDB's default allocator, which `memory_limit` does not see: 1.3 to 2.6 KB for a
  token, for DuckDB's own SQL too. That is how DuckDB is, and the door adds nothing to it.
- What a request becomes in DuckDB - its parsed statements, plans and their constants - is DuckDB's, and not counted by it.
- What malloc adds to a block is not counted: 33 KB take 48 on macOS.
- OpenSSL's own structures, the threads and their stacks, and small texts such as names are not counted, about 75 KB for an idle connection
  with its DuckDB connection; `tsql_max_connections` bounds them.
- Clients that do not read get 701 where the door took more than `memory_limit` before.
- When many clients sign in at once under a small limit, a few may still get 701 for their first SET: 0 to 5 of 400 at 300 MB, since the scrypt of
  four logins alone is 67 MB. Before the room was left free it was a third to a half of them.
- SQL Server waits for memory before it gives 701; the door refuses at once.

## Alternatives considered

- **`BufferManager::GetBufferAllocator()`**: counts and allocates in one step, but always refuses when there is no room, so that an answer half sent
  would fail for one piece.
- **A budget for all answers of the door, with waiting**, as duckdb-acl has: it keeps up to a quarter of the limit for one stream. Here a client
  costs one piece, and what is left is bounded by the number of connections. The queue before a request is the platform's.
- **The platform's queue called with a wait inside**: a cancel of the client could not end it.
- **Smaller arenas of glibc by `mallopt`**: a setting of the whole process, which is not the extension's.
- **A smaller limit for a request**: it may be one harmless value.

## Decisions

By the owner, 2026-12-26:

- Error 701 at once when the pool is empty; waiting belongs to the platform's queue, which sees all doors.
- One place in the queue for a request, not for each statement in it: a batch that waits half way holds its temporary tables and its
  transaction.
- Of a request inside of an open transaction the platform is told, and it decides.
- Sizes and times are settings or the platform's, never constants in the code.
