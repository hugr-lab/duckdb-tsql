# Spec 002: the TDS door - logins, sessions, batches and parameters

- **Status**: implemented; step 5 revised on 2026-12-25, the time zone added on 2026-12-26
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
| TDS 7.4 and TDS 8 (strict), TLS always; MARS; cancel; connection reset; tokens (FEDAUTH) for a platform (spec 011) | Kerberos |
| SQL logins from `tsql_login` secrets, or checked by the platform (spec 011); the platform contract for acl | the system catalog: four-part names' rowset procedures, `sys.*`, SSMS |
| SQL batches, `sp_executesql`, `sp_prepare` and its family, the two describe procedures | server cursors (INSERT through a linked server), BULK, table-valued parameters |
| transactions, typed results, SQL Server's error numbers | OUTPUT parameters and the variables of a batch |

**This narrows version 1 of spec 001.** There, version 1 is done when a linked server reads by OPENQUERY *and four-part names*, and
when SSMS connects. Both need a system catalog, which is separate work of its own size. This spec is done with OPENQUERY,
`EXEC ... AT` and `sqlcmd`; the catalog follows as the next spec of the door.

## Design

### Surface

```sql
CREATE SECRET reader (TYPE tsql_login, USER 'reader', PASSWORD '...');
CALL tsql_serve('tds://127.0.0.1:1433', cert := '/tls/cert.pem', key := '/tls/key.pem');
FROM tsql_connections();
CALL tsql_stop('tds://127.0.0.1:1433');
```

- `tsql_serve` fails when the certificate or the key is missing, or when acl is loaded without a usable platform (below). It listens
  where the URI says; there is no default address.
- `tsql_stop` cancels running requests, rolls back and joins the threads. Closing the database does the same. A client's DuckDB
  connection keeps the database open, so the door looks several times a second whether only its own connections do.
- A process that exits with a door open stops it too (not on Windows, where its threads are gone by then). C++ destroys static objects made
  after the door started before that, so what the door's threads use is never a static object with a destructor. DuckDB's own
  grammar is one: the first door makes it before it registers its end.
- Requests run on threads with a stack of 16 MB: `max_expression_depth` lets through what overflows a default one. The stack is made for
  DuckDB's default of 1000, so on a door a larger value does not hold, whoever set it: a client could end the process otherwise.
- A reset that keeps the open transaction (status 0x10, SqlClient's TransactionScope) drops the temporary tables within it and
  restores the login's environment.
- Neither function can be called through a door, nor on a connection that a function such as `json_execute_serialized_sql` opens for itself
  while it works for a client, and `tsql_serve` obeys `enable_external_access`. The certificate and the key are
  read through DuckDB's file system. A renewed pair is taken while the door serves: spec 014.
- Settings, all GLOBAL: `tsql_max_connections` (default 1000), `tsql_max_logins` (100), `tsql_max_logins_per_address` (0: no limit), `tsql_login_timeout` (15 s),
  `tsql_login_grace` (2 s, 0: off) and
  `tsql_token_timeout` (300 s) with `tsql_max_token_waits` (0: half of the connections), spec 011; the sizes of spec 010.
- `tsql_connections()` lists the signed-in connections of every door of the database: `id` (a counter, never reused), `spid`,
  `login`, `database`, `client` (the program's name), `address`, `state` (`idle` or `running`), `started`. Never a statement's text.
  It cannot be called through a door. `client` is what the program says of itself; `database` follows `USE`. A client is listed
  before it has the answer to its login, and no longer once its connection ends.
- `tsql_doors()` has a row of numbers for each door: spec 010.

### Layers

| Layer | Knows | Source |
| --- | --- | --- |
| Listener | accept, limits before the login | new |
| Channel | socket, TLS inside PRELOGIN or first | new |
| Login | PRELOGIN, LOGIN7, the verifier, the platform's `Open` | new |
| Mux (`TdsConnection`, `TdsLane`) | TDS packets, SMP frames per MARS session, windows | new |
| Session (`TdsSession`) | database, transaction, temporary objects, prepared handles | new |
| Request (`TdsWorker`) | batch, RPC, transaction manager; tokens of the answer | new |
| Values | type descriptions, rows out, parameters in | mssql-extension |

Mux does not know DuckDB and Request does not know SMP, so a front (docs/design.md 6) can reuse the first four alone.

### Login

- Encryption always covers the whole connection. A client that cannot encrypt is refused; one that asks for none is told it is
  required. TDS 7.x uses TLS 1.2; TDS 8 uses 1.2 or 1.3 with ALPN `tds/8.0`.
- A TLS record never holds two packets: a linked server of SQL Server 2022 closes the connection on one that does (error 10054),
  where one of 2025 reads it.
- MARS is accepted when the client asks: MSOLEDBSQL refuses a server that does not.
- The only feature acknowledged is UTF8_SUPPORT. The packet size is the client's, between 512 and 16192 (32767 in TDS 8).
- A client that leaves the packet size to the server (0 in LOGIN7) gets 4096, as from SQL Server, and 16192 when it asks for MARS. That is
  MSOLEDBSQL in a linked server, whatever its provider string says: it lets 4 packets be on their way, so over a network the packet's size is
  its speed. Measured with 1 ms added to a round trip, SQL Server 2019, 2022 and 2025: 0.25-0.29 million rows of four numbers a second with
  4096, 0.95-0.98 with 16192; rows of 4000 characters 7 and 25-29 MB/s.
- Not over 16192 in TDS 7.x, since Microsoft's drivers fail to encrypt their own requests in packets close to a TLS record ("Packet size too
  large for SSL Encrypt/Decrypt operations"): ODBC 18 from 16360 on, a linked server at 16383 and not yet at 16368. SQL Server 2025
  gives 16192 to one that asks for 16383.
- A client does not confirm the size, it cuts its next requests by it. Seen on the wire: ODBC 18 and the linked servers of SQL Server 2019,
  2022 and 2025 send and take the size the door gave.
- `tsql_login` stores a scrypt verifier (docs/design.md 4.4): `$scrypt$ln=14,r=8,p=5$<salt>$<hash>`. Only these parameters are
  accepted: others would make a known login take another time than an unknown one. An unknown login costs the same work as a known one.
- At most `tsql_max_logins` connections (100) may be before their login: the next ones wait in the listener's queue. When these places or those of
  `tsql_max_connections` are taken, the one that has sent nothing for the longest time makes room (a client begins at once, so not one that came
  within the last 0.2 s). When nobody is silent and another client asks, the one goes that came first, has had
  `tsql_login_grace` (2 s) and is waited for by the door. Who waits for its password to
  be checked, or gets a token, is not in the way. `tsql_max_logins_per_address` limits the clients of one address that sign in at
  once, those that get a token among them.
  It is off (0) by default: a linked server opens many connections from one address, and behind a proxy all clients have one.
- What TLS answers by itself waits for the next answer; a client that makes it more than a packet is sent away.
- At most 4 passwords are checked at once, and fewer than there are cores, but one at least; a client that has left loses its turn. A
  check takes about 120 ms of one core (measured on an M4 Max) and 16 MB. The others wait their turn, in the order they came, within the
  login's time (`tsql_login_timeout`). The hash runs on up to 4 threads that stay until the door ends, and not on the client's: glibc keeps
  the 16 MB for the thread that took them (spec 010).
- Every refusal is error 18456 with no reason; an unknown database is 4060. The reason goes to DuckDB's log.
- An entry of the log that cannot be written is lost, and the door goes on. Control characters in it are escaped (`\n`, `\x1B`; a backslash is
  doubled): a client chooses its names, and may not write lines of its own.

**Guessing passwords** is limited by the price of a check and nothing else: 4 at once are at most some 35 guesses a second for the
whole door. The door remembers no failures and blocks no login and no address, so nobody can lock a user out. A failure closes the
connection and is logged with its login and address, for whoever wants to block further out. The passwords have to be strong.

### The platform: how acl joins

acl does not join through functions named in settings. It registers a C++ object, as acl-otel does with acl: a header-only
contract with a magic and a version, found by name in DuckDB's `ObjectCache` (`src/include/tds_platform.hpp`). `Open` answers with
an object for the session, which has the other calls.

| Call | When | What for |
| --- | --- | --- |
| `Open(login)` | once for each connection, in the place of a check by the door (spec 011) | acl decides who that is and opens a session, or refuses with a reason for the log |
| `Name()` | right after `Open` | the user in `SUSER_SNAME()` and `tsql_connections()` |
| `Bind(context)` | for each DuckDB connection the door opens for the client, before anything runs on it | acl decides every statement on it |
| `BeginUse()`, `EndUse(used)` | around each request | the session counts as active; what the request was (spec 010) |
| `Admit(ticket)`, `Leave(ticket)` | before a batch or a call, and when it is over | the platform's queue (spec 010) |
| `BeginRun(context, ticket)`, `EndRun(context)` | around each statement of a batch or a call | which request runs where: a queue by the memory of a plan (spec 013) |
| `DoorStarts(door)` | when a door has its port and is about to take clients | the platform reads its numbers (spec 010), and may refuse (spec 013) |
| `Ended()` | several times a second, for each session | whether acl has ended the session: killed, idle, expired |
| `BeginInternal(context)`, `EndInternal(context)` | around the door's own statements | they run as the node |
| `Close(reason)` | when the client's connection ends, whatever ended it | exactly once for each `Open` that let in |

- `Open` gets the login and the password as the client sent them, the address, the program and the database. The door reads no
  `tsql_login` secret beside a platform.
- The door's own statements are those no client wrote: dropping temporary tables of a call or before a reset, a
  transaction the client's library or `IMPLICIT_TRANSACTIONS` asks for, and the rollback of one left open. Copying the environment
  between MARS sessions runs no statement. **A `USE`, `SET` or `BEGIN` in a client's text is the
  client's**, and acl decides it.
- The contract passes no SQL text. acl reads statements where DuckDB parses them: spec 004. **acl knows a statement it decided by its
  text, so with a platform everything of a client runs with the text DuckDB parsed**, `TSQL <literal>`, and what the door makes of it
  (the `BEGIN` of a batch) carries that text too. The price: an error shows no line of the text, since DuckDB would count its place
  from the word `TSQL`.
- **A database is what the client calls one**: a virtual catalog of acl, or DuckDB's without acl. The login's database is opened as the
  client's `USE`, so acl decides it, and the door asks for the name with the client's `DB_NAME()`. acl puts a statement of its own in
  the place of a `USE`; the door notes what the client wrote where it parses `TSQL <literal>`, before acl's rule.
- **One session of acl for each TDS connection**, its MARS sessions included. Each has a DuckDB connection of its own, bound to
  that session. acl keeps the database of a `USE` in the session, so MARS sessions share it at once, and the door goes back to the one
  before with another `USE` when a call or a reset ends it. If it cannot, it disconnects the client.
- A reset leaves the session of acl open. It rolls back, drops temporary tables and handles, forgets options, and returns to the login's
  database: new DuckDB connections, bound again, and a `USE`.
- Nothing throws across the two binaries: a call answers with a status and a text. What is thrown all the same is a refusal.
- A refusal ends the connection: of `Open` or the first `Bind` as error 18456, later without an answer. The reason goes to the log only.
- **A session's end is its connection's** (acl's rule, its spec 238): what runs is interrupted, the transaction rolls back, the client is
  disconnected. A prepared handle runs as acl decided it when it was prepared, and ends with the session.
- **A door takes the platform once, when it starts.** What is registered with another version of the contract: `tsql_serve`
  fails. A platform registered after the start of a door without one: that door admits nobody any more, and says so in the log.
- **The door knows a platform by the contract alone**, never by the name of an extension (the owner, 2026-12-26). So an access control
  extension that does not know the contract does not limit the door: its clients sign in with `tsql_login` and have the instance's rights.
- The door's DuckDB connections change during a session (a reset, a MARS session): each new one is bound before it is used.
- The header is drafted here and tested with a toy platform. Its home is duckdb-ext-common, with a spec there; acl implements it.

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
  when it starts and gives it back when it ends. What a call sets ends with the call: a request beside it copies the environment
  the call found.
- Only the client's library (a transaction manager request) opens the shared transaction. `BEGIN TRANSACTION` in a MARS batch is the
  batch's own; one left open is rolled back with error 3997. After an error it is rolled back too, and the client gets that
  error alone, as with `SET XACT_ABORT ON`.
- A transaction cannot begin beside running requests (3988). `COMMIT` beside them rolls back (3981), a rollback beside them ends
  them (3998). Every request names its transaction, and a wrong one is refused (3989).

One thread reads each connection; it also takes the cancel, which is why it never runs a query. A session's requests run on a
thread that exists while they run. The work itself is on DuckDB's threads. At most 32 MARS sessions per connection.

### Statements

- A batch's or a call's text runs as `TSQL <literal>` (spec 004). The door never reads the text itself.
- What the door answers itself, by the kind of the parsed statement: `SET` options it only records, transaction statements, `USE`,
  `@@SPID`, `@@TRANCOUNT`, `@@VERSION`. The rest is the dialect's. **What a client can run is exactly what the dialect can parse**:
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
- Declarations have no limit of their number, as in SQL Server; the values of a call have (2100).
- **The declared type wins.** A value is cast to it before it is bound. `sp_prepare` has to describe the columns before any value:
  the door binds the text once with NULLs of the declared types (spec 004).
- A `varchar(n)` parameter becomes VARCHAR without a length: the client counts n in its own code page, and cutting by UTF-8
  bytes would damage the text.
- A handle belongs to the TDS connection and all its MARS sessions see it. DuckDB's plan belongs to a DuckDB connection, so
  each keeps its own copy. A text with several statements is not prepared, only kept.
- What a call's text sets (`SET`, `USE`) and the temporary tables it creates end with the call, as in SQL Server.
- Temporary objects are dropped where they are: a platform may keep them in another schema of `temp` than `main`.
- `EXEC sp_executesql` and its family inside a text are the same calls; one inside another goes 32 deep at most.
- `SET FMTONLY ON` sends the columns of what follows and runs nothing: JDBC describes a statement this way. An error ends it.
- A linked server sends `sp_reset_connection` in one message with the call before it, so a reset runs at its place there.
- Differences: `sp_describe_first_result_set` names no source tables and calls every column nullable; `char(n)` and `binary(n)`
  parameters are not padded; a transaction a call leaves open is not error 266.
- OUTPUT parameters, table-valued parameters, CLR types and Always Encrypted are refused with an error. A wrong call never costs
  the connection: the packets already say where the message ends.

### Values

One method, *chunk to TDS rows*; the codec of a column follows from its DuckDB type.

- Text is always UTF-8. `TSQL_VARCHAR(n)` (spec 003) is `varchar(n)`, a VARCHAR without a length is `varchar(max)`. A client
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
  `e6439962`, since 2026-12-30 `2beefcaa`). Its files are compiled as they are, never edited here.
- **51 files**, not the 16 of spec 001: `codec/` without `staging`, `tds/encoding/`, three of `tds/`, and `target_resolver`,
  `bcp_writer`, `mssql_column_info`, `mssql_value_serializer`, `mssql_counted_bytes`, `mssql_pooled_memory`, `backup_xpress`. That is
  the price of one method for every type.
- Three of them mention 20 functions of the rest of mssql-extension (its catalog, its connection). The door never calls them. The
  loadable's linker drops the code that does, but the `duckdb` and `unittest` binaries are linked without that, so **one file
  of ours defines the 20 as an internal error**. Checked: without it the link fails on exactly these, with it the link is clean. If
  mssql-extension splits these files later, the stubs go.
- New vcpkg dependencies: `openssl` and `simdutf`, at mssql-extension's versions (DuckDB's build refuses two versions of one port). OpenSSL
  starts without its configuration file, whose path is one of the machine that built it: the file can load libraries and take algorithms away.
- The distribution build checks submodules out recursively, so it also fetches mssql-extension's own duckdb: slower, and nothing to
  configure. `NOTICE` gains mssql-extension (MIT).
- Loading both extensions into one process works, because a loadable's symbols are private. **Linking both statically into one
  binary does not**, and is not supported.

### The time zone

A `datetime` has no zone, and SQL Server gives it the offset zero as a `datetimeoffset`. DuckDB takes ICU's setting `TimeZone`, which
is the machine's: the same query moved a value by an hour in Berlin and by none in a container. A connection of the door has
`TimeZone = 'UTC'` unless the client sets another (`QUACK SET TimeZone = '...'`), which a reset takes back. So GETDATE() and
SYSDATETIME() are in UTC, as in Azure SQL. `tsql_serve` loads ICU where DuckDB may load extensions by itself; without ICU there is no
such setting, and it is set as soon as there is one. A `TSQL` statement outside the door keeps the zone of its connection.

## Enforcement & security

- No plaintext and no way to turn that on. A password is wiped from memory after the check and never reaches a hook, a log or
  an error.
- **Without a platform every login has the rights of the DuckDB instance**, including its files and secrets: a trusted single node
  only. Under acl a principal cannot call `tsql_serve`: it is on acl's never list.
- No `tsql_login` secret: nobody gets in. A platform that fails refuses.
- `tsql_serve` without a platform has DuckDB read its persistent secrets, which it would do at the first login: `SET enable_external_access =
  false` after it leaves the logins working. Secrets that cannot be read are error 18456 for the client, the reason is in the log.
- Queries are not limited: one client may use all threads and memory of the instance. Under acl its resource groups are for that.
- Everything before the login comes from anyone: each length and offset is checked, a login message is at most 128 KB and a request
  `tsql_max_request_size` (64 MB). At most 2100 parameters per call and 100,000 handles per connection.

## Testing

| What | Where |
| --- | --- |
| secrets, `tsql_serve` errors, start and stop, settings | sqllogictest |
| wire: PRELOGIN, LOGIN7, SMP, call parsing, malformed input | a C++ test with its own small client, on every platform |
| real clients: ODBC and FreeTDS from Python, go-mssqldb, `sqlcmd` (the Go one); 250 connections at once | the Linux CI job, compared with output recorded from SQL Server 2025 (`test/clients/run.sh`) |
| SqlClient, JDBC, a linked server | the bench, needs Docker |
| ASan with UBSan, and TSan, with the mutation fuzzers | a separate Linux job on every pull request: our code and the door's test, against the release's prebuilt libduckdb (`scripts/ci/sanitize.sh`) |
| the platform | a C++ test with a toy one: refusals, each connection bound, a session ended during a query, `Close` exactly once, another version |

The clients run **the same program against SQL Server 2025 and against the door** and the outputs are compared line by line. The
prototype's results: SqlClient 53 of 54 lines equal, go-mssqldb 15 of 15, ODBC 21 of 21; the one difference is `count(*)`, BIGINT in
DuckDB. `SUM` of integers differs too: DECIMAL(38,0), where SQL Server answers int or bigint. 24,000 calls, most of them damaged,
gave no ASan or UBSan report.

**Done when**, without acl: OPENQUERY and `EXEC (..., ?) AT` read through the door from a linked server with a SQL login mapping;
`sqlcmd` connects and queries; the comparisons above hold on the extension; the suites pass on Linux, macOS and Windows.

**Not proven yet**: the door under acl: one session on several bound connections, their shared temporary tables, and `BEGIN` or `USE` from a client's text.

## Steps

Each is a pull request that leaves the tree working:

1. the submodule, the stubs, the vcpkg dependencies, chunk to rows with a C++ test: proves the build on all platforms first - **done**;
2. listener, TLS, login, `tsql_login`, a batch without MARS; a cancel and a connection reset too, since both came with the
   reading thread - **done**;
3. MARS, transactions - **done**;
4. calls with parameters, prepared handles, the describe procedures; the dialect takes declared types - **done**;
5. the rest, each its own pull request:
   1. the door sends `TSQL <literal>` (spec 004, steps 1 and 2);
   2. the sanitizer job - **done**;
   3. at most 4 password checks at once - **done**;
   4. `tsql_connections` - **done**;
   5. the platform contract, with the toy platform - **done**;
   6. real clients in CI against recorded answers, `sqlcmd`, load with many connections - **done**.

The door under acl itself is tested in acl's repository, after acl implements the contract. A batch of several statements there also
waits for acl's list of queries (spec 004).

## Alternatives considered

- **Hooks as SQL functions named in settings** (the first design, as quack's): the statement hook would compose text with a session
  handle in it, while acl now binds a connection from C++ and reads the client's text as written. A setting can also be changed.
- **acl compiled into tsql, or tsql into acl**: no contract to keep, but one release for both, and the door must serve without acl.
- **Counting failed logins** per login and address, with growing pauses: state to keep and to bound, and it refuses the right password
  too. The owner chose the least that protects the CPU (2026-12-25).
- **A separate codec library** for both extensions: a third repository to release in step, before the shared part has settled. The
  submodule can become one later without changing the door.
- **An own table of types and encoders**: tried in the prototype and dropped; it repeats what mssql-extension already tests.
- **Splitting mssql-extension's files first** instead of the stubs: cleaner, but it makes the door wait for another repository.
- **One DuckDB connection for all MARS sessions**: a slow reader would block the rest.
- **A DuckDB connection per session inside a transaction too**: they would not see one another's writes.

## Follow-ups

- The system catalog for four-part names and SSMS; server cursors.
