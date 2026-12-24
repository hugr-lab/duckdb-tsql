# Spec 002: the TDS door - logins, sessions, batches and parameters

- **Status**: accepted
- **Date**: 2026-12-24
- **Author**: hugr-lab

## Summary

`tsql_serve` makes a DuckDB process answer as a SQL Server: a client signs in with a SQL login over TLS, sends T-SQL
batches and parameterized calls, and reads typed rows. The values on the wire go through mssql-extension's codecs, compiled in
from a git submodule. A prototype has proven the protocol part against SqlClient, ODBC 18, JDBC, go-mssqldb, FreeTDS and a
SQL Server 2025 linked server; this spec moves it into the extension.

## Problem

The dialect (spec 001) runs only for someone who is already inside DuckDB. SQL Server and the Microsoft tools speak TDS and
nothing else, so today none of them can reach DuckDB or DuckLake through this extension.

## Scope

| In this spec | Later, each with its own spec |
| --- | --- |
| TDS 7.4 and TDS 8 (strict), TLS always; MARS; cancel; connection reset | FEDAUTH (Entra, OIDC), Kerberos |
| SQL logins from `tsql_login` secrets; the acl hooks | the system catalog: four-part names' rowset procedures, `sys.*`, SSMS |
| SQL batches, `sp_executesql`, `sp_prepare` and its family, the two describe procedures | server cursors (INSERT through a linked server), BULK, table-valued parameters |
| transactions, typed results, SQL Server's error numbers | OUTPUT parameters and variables (they need T-SQL batches) |

**This narrows version 1 of spec 001.** There, version 1 is done when a linked server reads by OPENQUERY *and four-part names*, and
when SSMS connects. Both need a system catalog, which is separate work of its own size. This spec is done with OPENQUERY,
`EXEC ... AT` and `sqlcmd`; the catalog follows as the next spec of the door.

## Design

### Surface

```sql
CREATE SECRET reader (TYPE tsql_login, USER 'reader', PASSWORD '...');
CALL tsql_serve('tds://127.0.0.1:1433', cert := '/tls/cert.pem', key := '/tls/key.pem');
FROM tsql_connections();   -- id, login, database, client, address, state, started; never a statement's text
CALL tsql_stop('tds://127.0.0.1:1433');
```

- `tsql_serve` fails when the certificate, the key or a named hook is missing. It listens where the URI says; there is no default
  address.
- `tsql_stop` cancels running requests, rolls back and joins the threads. Closing the database does the same. A client's DuckDB
  connection keeps the database open, so the door looks several times a second whether only its own connections do.
- Requests run on threads with a stack of 16 MB: `max_expression_depth` lets through what overflows a default one.
- A reset that keeps the open transaction (status 0x10, SqlClient's TransactionScope) drops the temporary tables within it and
  restores the login's environment.
- Neither function can be called through a door, and `tsql_serve` obeys `enable_external_access`. The certificate and the key are
  read through DuckDB's file system.
- Settings, all GLOBAL: `tsql_max_connections` (default 1000), `tsql_login_timeout` (15 s), and the three hooks of
  docs/design.md 4.2. **A door reads the hooks once, when it starts**: a later `SET` cannot take acl off a running door.

### Layers

| Layer | Knows | Source |
| --- | --- | --- |
| Listener | accept, limits before the login | new |
| Channel | socket, TLS inside PRELOGIN or first | new |
| Login | PRELOGIN, LOGIN7, the verifier, the connect hook | new |
| Mux (`TdsConnection`, `TdsLane`) | TDS packets, SMP frames per MARS session, windows | new |
| Session (`TdsSession`) | database, transaction, temporary objects, prepared handles | new |
| Request (`TdsWorker`) | batch, RPC, transaction manager; the statement hook; tokens of the answer | new |
| Values | type descriptions, rows out, parameters in | mssql-extension |

Mux does not know DuckDB and Request does not know SMP, so a front (docs/design.md 6) can reuse the first four alone.

### Login

- Encryption always covers the whole connection. A client that cannot encrypt is refused; one that asks for none is told it is
  required. TDS 7.x uses TLS 1.2; TDS 8 uses 1.2 or 1.3 with ALPN `tds/8.0`.
- MARS is accepted when the client asks: MSOLEDBSQL refuses a server that does not.
- The only feature acknowledged is UTF8_SUPPORT. The packet size is the client's, between 512 and 16383 (32767 in TDS 8).
- `tsql_login` stores a scrypt verifier (docs/design.md 4.4): `$scrypt$ln=14,r=8,p=5$<salt>$<hash>`. Only these parameters are
  accepted: others would make a known login take another time than an unknown one. An unknown login costs the same work as a known one.
- At most 100 connections may be before their login; failed logins are throttled per login and per address.
- Every refusal is error 18456 with no reason; an unknown database is 4060. The reason goes to DuckDB's log.

### MARS and where a request runs

SMP starts after the login's answer, not after PRELOGIN. A DuckDB connection runs one query at a time, so:

| State | DuckDB connection | Result |
| --- | --- | --- |
| no transaction | one per MARS session, temporary objects shared | streamed |
| a transaction is open | one, shared; requests take turns | complete first (it may spill to disk), then sent |

The second row exists for a common pattern: reading rows and writing for each of them on a second session. A streamed reader would
hold the connection and the write would wait for ever. The price is a later first row inside a transaction.

The rest is as recorded from SQL Server 2025:

- What `SET` and `USE` change in one session, a request that starts later in another sees: a request copies the client's environment
  when it starts and gives it back when it ends.
- Only the client's library (a transaction manager request) opens the shared transaction. `BEGIN TRANSACTION` in a MARS batch is the
  batch's own; one left open is rolled back with error 3997.
- A transaction cannot begin beside running requests (3988). `COMMIT` beside them rolls back (3981), a rollback beside them ends
  them (3998). Every request names its transaction, and a wrong one is refused (3989).

One thread reads each connection; it also takes the cancel, which is why it never runs a query. A session's requests run on a
thread that exists while they run. The work itself is on DuckDB's threads. At most 32 MARS sessions per connection.

### Statements

- A batch's or a call's text runs as `TSQL <text>`, passed through the statement hook when one is set; NULL refuses it.
- What the door answers itself, without DuckDB: `SET` options it only records, transaction statements, `USE`, `@@SPID`,
  `@@TRANCOUNT`, `@@VERSION`. The rest is the dialect's. **What a client can run is exactly what the dialect can parse**:
  `DECLARE`, `IF` and other batch logic are not part of this spec.
- A text with several statements gives one result per statement.
- **An error inside a transaction ends its use**, as DuckDB does and as SQL Server does with `XACT_ABORT ON`: the following
  statements, a `COMMIT` too, get error 3930 until the client rolls back. A cancel counts as an error, and so does closing a
  MARS session during its query. A name that does not exist (207, 208) does not.
- `BEGIN`, `COMMIT`, `ROLLBACK TRANSACTION`, `IF @@TRANCOUNT > 0` before them and `SET IMPLICIT_TRANSACTIONS` work as in SQL Server.
  Savepoints and SERIALIZABLE are refused: DuckDB has neither. A TransactionScope asks for SERIALIZABLE unless told otherwise.
- A cancel interrupts only its own MARS session. The answer always ends with the attention bit, also when the query had finished.
- `sp_reset_connection`, as a call or as the packet's bit: rollback, a new DuckDB connection, handles dropped.

### Parameters and prepared handles

- `sp_executesql`, `sp_prepare`, `sp_prepexec`, `sp_execute`, `sp_unprepare`, `sp_describe_first_result_set` and
  `sp_describe_undeclared_parameters` (ODBC and JDBC use the last two); by name or number; several calls in one message. Any
  other name is a procedure of the dialect's `EXEC`.
- **The declared type wins.** The dialect gets the declarations with the text and turns `@a` into a cast of the parameter to its
  declared type, so the result's columns are known before any value: `sp_prepare` has to describe them.
- A `varchar(n)` parameter becomes VARCHAR without a length: the client counts n in its own code page, and cutting by UTF-8
  bytes would damage the text.
- A handle belongs to the TDS connection and all its MARS sessions see it. DuckDB's plan belongs to a DuckDB connection, so
  each keeps its own copy. A text with several statements is not prepared, only kept.
- What a call's text sets (`SET`, `USE`) and the temporary tables it creates end with the call, as in SQL Server.
- `EXEC sp_executesql` and its family inside a text are the same calls; one inside another goes 32 deep at most.
- `SET FMTONLY ON` sends the columns of what follows and runs nothing: JDBC describes a statement this way. An error ends it.
- A linked server sends `sp_reset_connection` in one message with the call before it, so a reset runs at its place there.
- Differences: `sp_describe_first_result_set` names no source tables and calls every column nullable; `char(n)` and `binary(n)`
  parameters are not padded; a transaction a call leaves open is not error 266.
- OUTPUT parameters, table-valued parameters, CLR types and Always Encrypted are refused with an error. A wrong call never costs
  the connection: the packets already say where the message ends.

### Values

One method, *chunk to TDS rows*; the codec of a column follows from its DuckDB type.

- Text is always UTF-8. `MSSQL_VARCHAR(n)` (spec 003) is `varchar(n)`, a VARCHAR without a length is `varchar(max)`. A client
  without UTF8_SUPPORT (go-mssqldb) gets `nvarchar` of the same length, as from SQL Server itself.
- `sql_variant` is sent as such, each value with its own type; a value it cannot hold (a list, a text over 8000 bytes) fails
  the query. A plain VARIANT may hold anything, so it is sent as text.
- Types SQL Server has no counterpart for (INTERVAL, ENUM, lists, structs, maps) are sent as text.
- A value the target type cannot hold (a date beyond year 9999, a HUGEINT over 38 digits) fails the query, not the connection.

### Errors

Clients branch on the number. Calls use SQL Server's (137, 201, 2812, 8144, 8178, 8179 and others). DuckDB's errors map by
kind: parser 102, a missing table 208, a missing column 207, conversion 245, constraints 2627, 515 and 547, a write conflict 3960; the
rest are 50000 with DuckDB's message.

### The codecs: a submodule

- `third_party/mssql-extension`, pinned to a commit on its main that uses the same DuckDB version as ours (first pin
  `e6439962`). Its files are compiled as they are, never edited here.
- **49 files**, not the 16 of spec 001: `codec/` without `staging`, `tds/encoding/`, three of `tds/`, and `target_resolver`,
  `bcp_writer`, `mssql_column_info`, `mssql_value_serializer`, `backup_xpress`. That is the price of one method for every type.
- Three of them mention 15 functions of the rest of mssql-extension (its catalog, its connection). The door never calls them. The
  loadable's linker drops the code that does, but the `duckdb` and `unittest` binaries are linked without that, so **one file
  of ours defines the 15 as an internal error**. Checked: without it the link fails on exactly these 15, with it the link is clean. If
  mssql-extension splits these files later, the stubs go.
- New vcpkg dependencies: `openssl` and `simdutf`, at mssql-extension's versions (DuckDB's build refuses two versions of one port).
- The distribution build checks submodules out recursively, so it also fetches mssql-extension's own duckdb: slower, and nothing to
  configure. `NOTICE` gains mssql-extension (MIT).
- Loading both extensions into one process works, because a loadable's symbols are private. **Linking both statically into one
  binary does not**, and is not supported.

## Enforcement & security

- No plaintext and no way to turn that on. A password is wiped from memory after the check and never reaches a hook, a log or
  an error; the text a hook returns can hold a session handle and is never logged.
- **Without hooks every login has the rights of the DuckDB instance**, including its files and secrets: a trusted single node only.
  Under acl, acl's own function starts the door and sets the hooks; `tsql_serve` is on acl's never list.
- No `tsql_login` secret: nobody gets in. A hook that fails refuses.
- Everything before the login comes from anyone: each length and offset is checked, a login message is at most 128 KB and a request
  64 MB. At most 2100 parameters per call and 100,000 handles per connection.

## Testing

| What | Where |
| --- | --- |
| secrets, `tsql_serve` errors, start and stop, settings | sqllogictest |
| wire: PRELOGIN, LOGIN7, SMP, call parsing, malformed input | a C++ test with its own small client, on every platform |
| real clients: ODBC and FreeTDS from Python, go-mssqldb | the Linux CI job, compared with output recorded from SQL Server 2025 |
| SqlClient, JDBC, `sqlcmd`, a linked server | the bench, needs Docker |
| ASan with UBSan, and TSan, with the mutation fuzzers | a separate Linux job |

The clients run **the same program against SQL Server 2025 and against the door** and the outputs are compared line by line. The
prototype's results: SqlClient 53 of 54 lines equal, go-mssqldb 15 of 15, ODBC 21 of 21; the one difference is `count(*)`, BIGINT in
DuckDB. 24,000 calls, most of them damaged, gave no ASan or UBSan report.

**Done when**, without acl: OPENQUERY and `EXEC (..., ?) AT` read through the door from a linked server with a SQL login mapping;
`sqlcmd` connects and queries; the comparisons above hold on the extension; the suites pass on Linux, macOS and Windows.

**Not proven yet**: Windows (the prototype uses POSIX sockets), `sqlcmd`, load with many connections, the door under acl, and
client texts through the dialect (the prototype sent DuckDB SQL).

## Steps

Each is a pull request that leaves the tree working:

1. the submodule, the stubs, the vcpkg dependencies, chunk to rows with a C++ test: proves the build on all platforms first - **done**;
2. listener, TLS, login, `tsql_login`, a batch without MARS; a cancel and a connection reset too, since both came with the
   reading thread - **done**;
3. MARS, transactions - **done**;
4. calls with parameters, prepared handles, the describe procedures; the dialect takes declared types - **done**;
5. the hooks, throttling, `tsql_connections`, the sanitizer job.

## Alternatives considered

- **A separate codec library** for both extensions: a third repository to release in step, before the shared part has settled. The
  submodule can become one later without changing the door.
- **An own table of types and encoders**: tried in the prototype and dropped; it repeats what mssql-extension already tests.
- **Splitting mssql-extension's files first** instead of the stubs: cleaner, but it makes the door wait for another repository.
- **One DuckDB connection for all MARS sessions**: a slow reader would block the rest.
- **A DuckDB connection per session inside a transaction too**: they would not see one another's writes.

## Follow-ups

- The system catalog for four-part names and SSMS; FEDAUTH; server cursors.
- mssql-extension: register `MSSQL_VARCHAR` only when absent (today it fails to load after tsql), cut on cast, a common type rule.
- A check on INSERT into `MSSQL_VARCHAR(n)`: SQL Server fails with 2628, DuckDB cuts.
