# duckdb-tsql: design

- **Status**: research and a prototype of the dialect (2026-11). The door exists as a Python bench proxy only.
- **Sources**: the research notes behind this design (the door's dated decisions, Fabric parity, the function catalog,
  the parser survey; Russian) are kept locally in `design/001-founding-research/`, which is not committed. The bench
  is in [../bench/README.md](../bench/README.md); the specs are in [../specs/](../specs/README.md).

## 1. What and why

One DuckDB extension, `tsql`: a T-SQL dialect for DuckDB's PEG parser that parses into DuckDB's own AST, and a TDS
server (the door) that lets Microsoft clients talk to DuckDB as to a SQL Server.

- **SQL Server attaches DuckDB (and DuckLake) as a linked server.** Four-part names in mixed queries let SQL Server's
  distributed optimizer push parts of a plan to DuckDB; OPENQUERY / `EXEC (...) AT` run whole statements there. This is
  pg_duckdb / pg_ducklake for SQL Server, out of process: nothing can be loaded into SQL Server itself.
- **Microsoft tools work as with SQL Server, Azure SQL or a Fabric warehouse**: Power BI (Import, DirectQuery, query
  folding), SSMS, Azure SQL Elastic Query, SQL Server Agent.
- **Automation**: Agent jobs and triggers (through a transactional outbox) write to DuckLake.
- **The functional target is the T-SQL surface of the Fabric Data Warehouse**, with UTF-8 `varchar` and the
  `Latin1_General_100_BIN2_UTF8` collation, so nothing is converted on the wire.

## 2. Packaging and modes

- One extension, dialect and door together, on stock DuckDB. The door does nothing until `tsql_serve(...)`.
- **On its own** (a single node, no acl), as quack: logins from `tsql_login` secrets, T-SQL runs with the instance's
  rights.
- **With acl**: acl registers a platform with the door (C++, spec 002) and binds each of its connections; it decides the
  tree DuckDB parsed, never a text.
- **hugr cluster**: the same extension on the nodes, a TDS listener on the platform's front. Not in the hugr-node
  image: a cluster profile installs it where Microsoft clients exist
  (`ACL CLUSTER INSTALL EXTENSION tsql VERSION '...' [IN GROUP g]`); AWS, GKE and sovereign deployments never have it.

### The TDS codec: mssql-extension as a submodule, its codec files compiled in

- **mssql-extension is a git submodule** (`third_party/mssql-extension`; its own submodules are not needed, though
  the distribution build fetches them), pinned to a commit; tsql's CMake compiles a list of its files into the extension.
  No separate codec repository, no change in mssql-extension.
- **The list** is in `CMakeLists.txt`: 49 files - `codec/` without `staging`, `tds/encoding/`, `tds_types`,
  `tds_column_metadata`, `tds_row_reader`, and `target_resolver`, `bcp_writer`, `mssql_column_info`, `mssql_value_serializer`,
  `backup_xpress`. They serve one method for every type, *chunk to TDS rows* (`TdsRowStream`), and the parameters of calls.
- **Stubs**: three of the files mention 15 functions of mssql-extension's catalog and connection. The door never calls them;
  `src/mssql_codec_stubs.cpp` defines them as an internal error, so that every binary links.
- **Dependencies**: `openssl` and `simdutf` through vcpkg at mssql's pins (simdutf 6.1.1, openssl 3.6.0). The overrides
  must match every extension built beside it: since DuckDB v2.0.1 `merge_vcpkg_deps.py` refuses two different overrides
  of one port (mssql follows duckdb-azure's OpenSSL for that reason).
- **Not taken**: the connection and its pool, sockets and TLS as a client, the auth strategies (DuckDB secrets), the catalog.
- **New in tsql, the server half**: PRELOGIN answers, LOGIN7 and FEDAUTH_TOKEN parsing, the token writer (COLMETADATA,
  ROW/NBCROW, DONE, ENVCHANGE, LOGINACK, ERROR/INFO, RETURNVALUE, FEATUREEXTACK, FEDAUTHINFO, SESSIONSTATE), RPC and
  SQL_BATCH parsing, TLS in the server role, the GSSAPI acceptor. What proves generally useful can go upstream to
  mssql-extension later.
- **mssql and tsql load together**: a loadable extension's symbols are private - DuckDB builds it with hidden
  visibility and, on Linux, a version script exporting only `<name>_duckdb_cpp_init`
  (`extension/extension_build_tools.cmake`) - so the two copies of `duckdb::tds` never see each other. Only linking
  both statically into one binary would collide (a visible duplicate-symbol link error); that case would need a
  namespace rename and is not planned.
- **Coupling**: tsql depends on mssql's internal file layout. The submodule pin moves deliberately, with tsql's build
  and tests as the check.

## 3. The dialect

- **A grammar delta, not a separate parser.** A `DialectExtension` (DuckDB 2.0) changes DuckDB's PEG grammar where
  T-SQL differs; everything else stays DuckDB's. A batch is the statement `TSQL <literal>`, a rule
  of a grammar extension (spec 004).
- **Tokenizer**: lexical rewrites only - `[name]` to `"name"`, `@v` / `@@g` / `#t` / `##t` to quoted identifiers, `0x..`
  to `from_hex('..')` - with offsets mapped back to the source.
- **Grammar**: batches (`stmt; stmt` and `stmt stmt`), `TOP n [PERCENT]`, `CONVERT` / `TRY_CONVERT` (style parsed,
  ignored for now), `BIT`, `VARCHAR(MAX)` / `NVARCHAR(MAX)` / `VARBINARY(MAX)`, `EXEC[UTE] proc args` to `CALL`, optional
  `INTO` / `FROM` in INSERT, DELETE and MERGE.
- **Rewriter** (on the AST after the parse): TOP placed after ORDER BY, `TOP n PERCENT` as QUALIFY over numbered rows, since DuckDB's rounds down; `@@x` to `tsql_global('x')` (error 137 for one
  it does not know), `@x` to a named parameter; the schema `[a.b]` to the path `a.b` (spec 008);
  collations mapped to DuckDB's (`nocase`, `noaccent`) or dropped; functions mapped (ISNULL, IIF, LEN,
  DATALENGTH, CHARINDEX, DATEADD, DATEDIFF, DATEPART, EOMONTH, GETDATE, NEWID, ...); T-SQL type names registered
  (`datetime2`, `money`, `uniqueidentifier`, `sysname`, ...).
- **Status**: 3 test files, 47 assertions; 36 of 37 corpus statements parse (CROSS APPLY not yet). Built against
  DuckDB main (2010062a658): it needs post-2.0.0 APIs (`FunctionArgument`, literal constants, `count_t`). v2.0.1 has
  them (checked 2026-12-02, headers only); it also has main's later tokenizer change - a `TokenizerBehavior` owns its
  tokens - so `src/tsql_tokenizer.cpp` must collect the rewritten text's tokens in its own behavior and move them to the
  caller's, flushing before every forwarded hook (`OnStatementEnd` and `OnLastToken` append to the caller's vector).
- **The function catalog** (local research notes): 287 positions - SAME 72,
  RENAME 10, REWRITE 94, SHIM 74, GRAMMAR 5, SESSION 27, UNSUPPORTED 5 - with the P0-P2 plan, the silent-wrong-result
  list and 21 type decisions.
- **Known semantic hazards**: string `+`, int CAST rounding, decimal division type, DATEPART abbreviations and week,
  trailing spaces in comparisons, NULL ordering, AVG/SUM/COUNT result types, recursive CTEs without RECURSIVE.

## 4. The door

### 4.1 Surface

`tsql_serve(uri, cert, key)` / `tsql_stop(uri)`; a renewed certificate is taken while the door serves (spec 014). TLS is mandatory: SQL Server 2025 linked servers default to
`Encrypt=Mandatory` with a trusted certificate, Elastic Query validates the chain, and a SQL login's password in LOGIN7
is only obfuscated. TDS 7.4 with TLS 1.2 inside PRELOGIN first; TDS 8 (`Encrypt=Strict`, TLS first) later.

### 4.2 Authentication: the door checks logins, acl joins through a contract

**Spec 011 decides this anew** (2026-12-26): with a platform the door checks nobody. Passwords and tokens go to the platform, `tsql_login`
is for a door on its own, and there is no `tsql_issuer` secret. Where the text below says otherwise, the spec holds.

The extension serves on its own, as quack does: no acl and no hugr are needed. A login is checked by the door. acl
registers a platform, a C++ object behind a versioned header (spec 002, "The platform").

| method | version | the door checks | then, with a platform |
| --- | --- | --- | --- |
| SQL login | 1 | LOGIN7 user and password against a `tsql_login` secret (4.4) | it checks the login and the password itself (spec 011) |
| FEDAUTH | 2 | the token from LOGIN7, or from FEDAUTH_TOKEN after FEDAUTHINFO (MSAL); against a `tsql_issuer` secret if one exists | it gets the token and verifies it itself (acl: `acl_session_open`) |
| Kerberos / SSPI | later | a GSSAPI acceptor (keytab), SPNEGO; libgssapi by dlopen | it gets the verified principal |

- acl opens one session per TDS connection and binds it to every DuckDB connection the door opens for the client. TDS
  knows when a connection ends (quack does not), so the session closes at once instead of being swept.
- No SQL text and no session handle pass between them. acl decides the statements DuckDB parsed on a bound connection.
- **Without a platform every login gets the instance's own rights**, as with quack without acl: a single trusted node.
- A platform with another version of the contract: the door does not start. The door looks for no extension by its name: an acl that does not
  register a platform does not limit it.

**FEDAUTH** (version 2):
- MSAL: PRELOGIN answers FEDAUTHREQUIRED; after LOGIN7 the door sends FEDAUTHINFO with the STS and the SPN of one
  Entra tenant (from the `tsql_issuer` secret); the driver comes back with a token for that SPN.
- A token in LOGIN7 (SqlClient `AccessToken`, ODBC, JDBC): any trusted issuer, Keycloak included.
- **Which audience to trust is the platform's to say**, in its policy. The door names its own audience in FEDAUTHINFO and
  looks into no token. A SQL Server with a managed identity does not ask: its token is for `https://database.windows.net/`
  (section 7). One minted for any Azure SQL could be replayed to us, so a platform that takes this audience has to name the
  identity as well; and Entra's On-Behalf-Of does not exchange it, so tresor's delegation could not work.
- The PRELOGIN nonce must come back in FEDAUTH_TOKEN.
- `exp` is judged at the login only (acl's `connect` binding, spec 059): TDS cannot bring a new token mid-connection.
- Without a platform, the door verifies the token against the `tsql_issuer` secret (issuer, audience, STS, SPN) with
  ext-common's OIDC core, the one acl uses.

**Refusal**: error 18456 "Login failed for user '<login>'" with no reason; the reason goes to the log and, with acl,
to the audit. At most 4 passwords are checked at once; no login and no address is blocked.

**The criteria**, on the bench and without acl:
- version 1: a SQL Server linked server with a SQL login mapping reads through the door (OPENQUERY, four-part names);
  SSMS and `sqlcmd` connect with a SQL login and run queries. SSMS sends its own batches on connect and for Object
  Explorer (server properties, `sys.*` views); they are captured through the bench proxy first, as the linked
  server's were.
- version 2: the same with Entra - the linked server with a service principal
  (`Authentication=ActiveDirectoryServicePrincipal`), SSMS with Entra MFA, `sqlcmd -G`.

### 4.3 Statements

The door sends a client's batch or RPC as one statement, `TSQL <literal>`, and never reads the text itself (spec 004). The
rule comes from a grammar extension, so acl's grammar works beside it and acl decides the parsed tree.

- RPC parameters (`@P1`) are named parameters of the statement; their values are bound, with the declared types.
- The door's own statements run in the platform's internal scope, as the node. The login's database is the client's `USE`.
- Several statements in one batch come as a list. acl refuses it until its spec 235.

### 4.4 SQL logins: `tsql_login` secrets

```sql
CREATE SECRET eq_reader (TYPE tsql_login, USER 'eq_reader', PASSWORD '...', SCOPE 'login:eq_reader');
```

- **A verifier, not the password**: `PASSWORD` is salted and hashed (scrypt or argon2) when the secret is created;
  `VERIFIER` takes one computed elsewhere (tresor). A leaked secret does not let anyone log in. Comparison in constant
  time.
- **Any secret storage**: memory, `local_file`, or tresor's, read for the login only. Rotation through tresor: a
  second verifier for the rotation window, the new password pushed to the consumer
  (`ALTER DATABASE SCOPED CREDENTIAL`, `sp_addlinkedsrvlogin` through mssql-extension), then the old verifier removed.
- DuckDB matches scopes by prefix (`login:eq` would match `login:eq_reader`): `USER` is compared exactly after the
  lookup.
- **A local login has no IdP token**, so tresor's delegation (ext-common spec 005, built on exchanging the session's
  token) does not serve it: it reads what acl grants, and no secret as a user. An account that needs those signs in
  through the IdP.
- Later, on acl's side and only if needed: a login without a secret passed to acl for the IdP's password grant or
  client credentials (the Flight door's spec 064). Not in the door's version 1.

### 4.5 Sessions

- One TDS connection, one acl session (`acl_session_open`), whose life is the connection's.
- A DuckDB connection is taken from a pool and kept only while the session holds state: an open transaction, `#temp`,
  prepared handles, cursors, the view-as mode. SET options, the database and the language live in the TDS session
  record. A linked server fits: each use is a short transaction with `sp_reset_connection` after it.
- `acl_session_token_binding = 'connect'`: TDS cannot present a new token inside a connection, so `exp` is judged at
  the login only (Azure SQL behaves the same).
- `sp_reset_connection` resets the DuckDB connection's state, not the acl session.
- SESSIONRECOVERY (optional): the node sends SESSIONSTATE with the door's state and `acl_session_state` (acl spec 135's
  codec, `fRecoverable` = not pinned); a client that reconnects with it gets its context back through spec 135's
  takeover.

## 5. What acl needs (addenda to duckdb-acl)

1. The platform contract of spec 002: `Open`, `Bind`, `Use`, `Ended`, `Internal`, `Close`; `tsql_serve` in the never set.
2. Its native users (`acl_user`) for passwords, and its issuers for tokens (spec 011).
3. A list of queries as one statement (acl spec 235): batches of several statements.
4. The placement refusal through the contract, machine-readable (reason and groups, as `x-acl-resource-groups`).
5. The door's name in session events and the audit (`door = 'tds'`).
6. `acl_session_state(handle)` and opening with a state (spec 135), for SESSIONRECOVERY.
7. Later: a login by a verified Kerberos principal; a password for the IdP when no login secret exists.

Fallback kept on file: `acl_session_recover(token, state)` - reopen with the login token without checking `exp`,
bounded by a max age from `iat`, refused after a kill or under `every_use`.

## 6. hugr cluster

- **The front holds both TCP connections**; clients never see nodes, which are private. The TDS login ends on the
  front (TLS, PRELOGIN, LOGIN7, FEDAUTH; SQL logins and Kerberos later); nodes accept only the front's connections.
- **Placement is the node's** (acl spec 096, hugr-platform spec 002): the front seats a connection on a node of the
  default group; a node of the wrong group refuses with `wrong_resource_group` and the right groups; the front re-seats
  it there. A group without a node: the front tells the orchestrator a client waits, holds the login up to the group's
  `wakeWait`, and seats it when a node comes up. The default group keeps at least one node.
- **Lifetime**: the client's TCP never outlives its acl session. The front closes connections only while idle - past
  `tdsIdleClose` (below `acl_session_idle_timeout`), past `tdsMaxAge`, for a drain or a rebalance, after a kill, when the
  node dies. The client reconnects with a new login; the acl session is simply created again. The front knows whether
  a connection is pinned from a service signal at the start of each node response.
- **Front to node: TDS itself, first one to one**: each client's connection has one of its own to a node. The front repeats the
  login there while the client waits, in another group after a refusal, and then passes the bytes on.
- **Later a pool** of TDS connections per node, each opened once with the front's own login and a
  `hugr-front` FeatureExt. A client message travels verbatim on any free pooled connection with a `hugr-session` header
  added to ALL_HEADERS; the response comes back verbatim (re-packetized to the client's size). ATTENTION rides the
  connection of its request; BULK_LOAD binds a pooled connection until the stream ends. Control RPCs:
  `sp_hugr_open` (token, the client's LOGIN7 without secrets, client address, SESSIONRECOVERY data -> session id and
  the login response, or the refusal's reason and groups), `sp_hugr_close`, `sp_hugr_sessions`. Sessions of a front
  replica without connections for N seconds are closed.
- **Why not translate TDS to Flight SQL on the front**: session state lives in the node's DuckDB connection; encoding
  rows costs CPU that belongs to the principal's resource group, not to the shared front; the TDS codec already exists
  in C++ (mssql-extension); chatty TDS (`sp_cursor` per row) would multiply round trips.
- **Automation**: Agent jobs come with a service identity that holds the app role `automation`; the resource group
  `automation` maps to a `HugrNodeGroup` of its own (with `doors.tds`), scaled to zero when idle.

## 7. The SQL Server side

**Linked server with an Entra service principal** (verified on SQL Server 2025, MSOLEDBSQL 19):

```sql
EXEC sp_addlinkedserver @server = N'HUGR', @srvproduct = N'', @provider = N'MSOLEDBSQL',
     @datasrc = N'<door address>',
     @provstr = N'Authentication=ActiveDirectoryServicePrincipal;Encrypt=Mandatory;User ID=<client id>';
EXEC sp_droplinkedsrvlogin N'HUGR', NULL;  -- no default self-mapping
EXEC sp_addlinkedsrvlogin N'HUGR', N'FALSE', N'hugr_automation', N'<client id>', N'<secret>';
EXEC sp_serveroption N'HUGR', 'rpc out', 'true';
-- Agent jobs: owner hugr_automation, not sysadmin
```

- The driver asks the STS the door names in FEDAUTHINFO for the SPN the door names, so the token's audience is
  hugr's - no password reaches the door.
- `User ID` is required for logins that are not sysadmin (error 7416 otherwise, with any provider string).
- Drop the default mapping: with Entra in the provider string, an unmapped login sends its own SQL credentials to Entra
  as client id and secret.
- Managed identity needs no secret; see below. It is one identity for the whole SQL Server.
- **The connected user's own Entra identity does not pass through a linked server** (pass-through exists only between
  SQL Managed Instances of one server trust group). One identity per connection: TDS has no "on behalf of". Personal
  identities come from direct clients (Power BI, SSMS) or, later, Kerberos delegation.
- **Elastic Query** supports SQL authentication only: the door needs a SQL login (a login secret, or client id and
  secret exchanged for a token).
- **Triggers to DuckLake**: a transactional outbox drained by a node (recommended); `EXEC AT` from a trigger works
  without DTC promotion but is autonomous; four-part DML in a trigger goes to MSDTC, which the door does not join.
- **Rows for a statement of `EXEC ... AT`** (spec 008): SQL Server sends no table variable to another server, but a `?` takes JSON.
  DuckDB unfolds it by the types written beside it; the same source works in a MERGE. 10 000 rows of three columns took 0.2 s,
  100 000 took 1.0 s. For more, DuckDB reads SQL Server itself through mssql-extension.

  ```sql
  DECLARE @j nvarchar(max) = (SELECT id, name, amount FROM @rows FOR JSON PATH, INCLUDE_NULL_VALUES);
  EXEC ('QUACK INSERT INTO t FROM (SELECT unnest(from_json(?::JSON,
    ''[{"id":"INTEGER","name":"VARCHAR","amount":"DECIMAL(18,4)"}]''), recursive := true))', @j) AT srv;
  ```

  Without INCLUDE_NULL_VALUES a NULL is left out of the JSON, and the column is NULL all the same.
- **What is stored without a cast is converted by DuckDB** (spec 009): 12.75 put into an `int` column is 13, where SQL Server stores 12, and a
  time put into a `datetime2(0)` column keeps its fraction. Say it in the statement: a written cast gives SQL Server's value, and `QUACK` has
  DuckDB's own functions. `FLOOR` is not the same for a number below 0: -12.75 becomes -13.

  ```sql
  EXEC ('INSERT INTO t (qty, seen) SELECT CAST(amount AS int), CAST(created AS datetime2(0)) FROM s') AT srv;  -- 12
  EXEC ('INSERT INTO t (qty) SELECT ROUND(amount, 0) FROM s') AT srv;                                          -- 13
  EXEC ('QUACK INSERT INTO t (qty) SELECT trunc(amount) FROM s') AT srv;                                       -- 12
  ```

  The text of `EXEC ... AT` arrives as it is written, so all of it runs in DuckDB. In a query over four-part names SQL Server decides what to
  send: it sends CAST, `FLOOR` and `CEILING`, and computes `ROUND` itself. A third argument of `ROUND` is not supported yet.
- **An answer of `EXEC ... AT` in a query of SQL Server.** `EXEC` cannot stand in FROM (error 156), so there is no
  `SELECT ... INTO t FROM (EXEC ...)` and no join with one. Two ways round it, run on SQL Server 2025 on 2026-12-26:

  ```sql
  -- a literal text: OPENQUERY stands wherever a table does, and SELECT INTO makes the table by DuckDB's types
  SELECT * INTO t FROM OPENQUERY(srv, 'QUACK SELECT grp, sum(x) AS total FROM db.main.src GROUP BY ALL');
  SELECT l.name, r.total FROM l LEFT JOIN OPENQUERY(srv, 'QUACK SELECT grp, sum(x) AS total FROM db.main.src GROUP BY ALL') r ON r.grp = l.id;

  -- with parameters: into a table that is there. Here the keys of a local table go along, so that only their rows come back
  EXEC sp_serveroption 'srv', 'remote proc transaction promotion', 'false';  -- once; else "Distributed transactions are not supported"
  DECLARE @ids varchar(max) = (SELECT STRING_AGG(CAST(id AS varchar(max)), ',') FROM l);
  INSERT #r EXEC ('QUACK SELECT id, x FROM db.main.src WHERE id IN (SELECT unnest(string_split(?, '','')::INTEGER[]))', @ids) AT srv;
  ```

  A VARCHAR comes as `varchar(max)`; a cast in the outer list gives a length. A ROLLBACK around `INSERT ... EXEC` takes back the rows in SQL
  Server only.
- **SSMS shows the tree of a linked server** (spec 008): databases, tables and views, a nested schema as `a.b`. `sp_catalogs`,
  `sp_tables_ex` and `sp_columns_ex` answer too.

**Linked server with a managed identity** (verified on 2026-12-29: SQL Server 2025 on an Azure VM with Windows, a system-assigned
identity, duckdb-acl as the platform; four-part names, `OPENQUERY`, `EXEC ... AT`, a join with a local table):

```sql
EXEC sp_addlinkedserver @server = N'HUGR', @srvproduct = N'', @provider = N'MSOLEDBSQL',
     @datasrc = N'<door address>', @provstr = N'Authentication=ActiveDirectoryMSI;Encrypt=Mandatory';
EXEC sp_addlinkedsrvlogin N'HUGR', N'FALSE', NULL, NULL, NULL;  -- for every login, see below
EXEC sp_serveroption N'HUGR', 'rpc out', 'true';
```

- The bench's door had a self-signed certificate, so its provider string also had `TrustServerCertificate=Yes`.
- This mapping is for every login of the SQL Server: whoever may use the linked server signs in as the identity. To let only
  some in, drop it (`sp_droplinkedsrvlogin N'HUGR', NULL`) and name them.
- Before it, on the VM: register SQL Server with the SQL IaaS Agent extension, give the identity the Entra role Directory Readers (without it
  Azure does not finish the next step), `az sql vm enable-azure-ad-auth`, and restart the SQL Server service (error 37563 until then).
- **The token is not made for the door.** The driver sends it in LOGIN7 and does not wait for FEDAUTHINFO: `aud`
  `https://database.windows.net/`, version 1.0, `iss` `https://sts.windows.net/<tenant>/`, without the roles of the door's application. Neither
  `ServerSPN` nor `Resource` in the provider string changed that.
- So the platform trusts this issuer and audience for the one identity it names (`appid`). Without the name any application or person of the
  tenant that can get a token for Azure SQL would fit. The policy itself is in the platform's documentation.
- Give the identity no rights in Azure SQL: whoever got hold of the token could sign in there too.

## 8. What clients send (captured)

**MSOLEDBSQL as a linked server provider** (SQL Server 2025, `bench/captures/linked_server.*`):

- PRELOGIN asks for MARS; LOGIN7 is TDS 7.4 with SESSIONRECOVERY (empty), DATACLASSIFICATION, UTF8_SUPPORT.
- After the login: `SELECT @@SPID`, `select collationname(0x0904D00034)`.
- Each use: `sp_reset_connection`, `SET XACT_ABORT OFF`, TRANS_MGR begin (read committed) and rollback (reads) or commit
  (DML) - even inside a local `BEGIN TRAN`, so reads never pin a connection between statements.
- OPENQUERY: `sp_prepare(@h OUT, NULL, N'text', 1)` for metadata only, then a batch.
- Four-part names: the rowset procedures `sp_tables_info_90_rowset_64`, `sp_columns_100_rowset` (41 columns),
  `sp_indexes_100_rowset`, `sp_check_constbytable_rowset`, `sp_table_statistics2_rowset`, then
  `DBCC SHOW_STATISTICS ... WITH HISTOGRAM_STEPS`; execution as `sp_getschemalock`, `sp_prepexec`, `sp_unprepare`,
  `sp_releaseschemalock`.
- Generated SQL: double-quoted identifiers, aliases without AS, `(15)` literals, `N'...'`, `@P1` parameters,
  `convert(datetime2(7), '...')`, `like N'..' COLLATE <collation>`, `TOP (n)`, ORDER BY pushed; functions, GROUP BY with
  AVG and DISTINCT are not pushed (a cost-based choice).
- INSERT through `sp_cursoropen` / `sp_cursor` (one per row) / `sp_cursorclose` inside one transaction: the door should
  buffer the rows and write once at commit (one DuckLake snapshot). UPDATE and DELETE through `sp_prepexec`.
- A trigger with four-part DML: MSDTC (`TM_GET_DTC_ADDRESS`, `TM_PROPAGATE_XACT`).
- An idle connection closed by the server: the next use opens a new one with a plain new login, no error. SQL Server
  closes idle provider connections itself after 4-5 minutes.

**Elastic Query** (Azure SQL Database, `bench/captures/elastic_query.log`):

- ODBC Driver 17, `AppName = Microsoft SQL Server`, SQL login from the credential, `Database` from `DATABASE_NAME`; TLS
  required with a trusted chain.
- No metadata requests at all (types come from the external table definition), no `sp_reset_connection`, no
  transactions.
- Every query is a batch prefixed with `SET NUMERIC_ROUNDABORT OFF; SET DATEFIRST 7; SET DATEFORMAT mdy;
  SET LANGUAGE N'us_english'; SET ANSI_NULLS ON; SET ANSI_WARNINGS ON; SET ANSI_PADDING ON; SET ARITHABORT ON;
  SET CONCAT_NULL_YIELDS_NULL ON;`, bracketed identifiers. Filters and LIKE (with COLLATE) are pushed, parameters go
  through `sp_executesql`; TOP/ORDER BY and GROUP BY are not pushed. `sp_execute_remote` arrives as a nested
  `sp_executesql`.
- One connection per head session; an idle close is survived.

**Entra FEDAUTH from a linked server** (`bench/captures/entra_fedauth.log`): PRELOGIN with `FEDAUTHREQUIRED=01` and
`MARS=01` (a server answering MARS=0 is refused); LOGIN7 FEDAUTH library 2 (MSAL), workflow 1; the driver follows the
server's FEDAUTHINFO (with a managed identity it does not: section 7); the token is v2 with `aud` = the door app,
`azp` = the service principal, `roles`; an added FEDAUTH ack in FEATUREEXTACK is accepted.

## 9. Open questions

- Power BI: Desktop (Import, DirectQuery, folding), the on-premises and VNet gateways, the Service; an ADBC / Flight SQL
  connector as the alternative route. Needs a Windows machine and a Power BI license.
- Other clients' behaviour on an idle close: SqlClient, ODBC, the Power BI gateway.
- A managed identity through Azure Arc, or a user-assigned one; `AccessToken=%s` linked servers; Kerberos (keytab in a pod, constrained delegation).
- MARS with several active SIDs; TDS 8 strict; DTC (not planned).
- Fabric parity gaps that change results silently (see the function catalog).

## 10. Decision log

| date | decision |
| --- | --- |
| 2026-11-02 | A T-SQL dialect as a PEG grammar delta producing DuckDB's AST; a `TSQL` marker per batch, no session dialect |
| 2026-11-02 | Functional target: Fabric Data Warehouse's T-SQL; UTF-8, `Latin1_General_100_BIN2_UTF8`, nothing converted on the wire |
| 2026-11-02 | Entra first for the door, as for the other hugr doors; Kerberos/SSPI deferred |
| 2026-11-02 | Not in the hugr-node image: installed by the cluster profile where needed |
| 2026-11-03 | The front holds both TCPs; the login ends on the front; nodes private; placement by the node's refusal; the orchestrator wakes empty groups |
| 2026-11-03 | Front to node over TDS: pooled connections, a session header, control RPCs; not gRPC, not a Flight SQL translation |
| 2026-11-03 | No client token kept anywhere past the login; the front closes idle connections before acl's idle timeout; a reconnect creates a new acl session |
| 2026-11-03 | One extension `tsql` (dialect and door), on stock DuckDB, auth by named functions like quack, acl mode through the spec 040 contract |
| 2026-11-03 | The door adds `TSQL`, `acl_session_sql` adds `ACL SESSION` |
| 2026-11-03 | Password logins: login secrets with verifiers (tresor in acl, rotated through it), else the IdP's password grant or client credentials |
| 2026-11-03 | PolyBase is out of scope (limited, tied to ODBC) |
| 2026-11-05 | The TDS codec comes from mssql-extension as a git submodule: tsql compiles 16 of its duckdb-free files; loadable symbols are private, so mssql and tsql load together without renames |
| 2026-12-02 | The extension serves on its own, as quack: SQL logins from `tsql_login` secrets (any storage, tresor's included); acl joins through connect, statement and disconnect hooks named in settings |
| 2026-12-02 | Version 1: SQL logins, done when a linked server with a SQL login mapping reads through the door and SSMS and sqlcmd connect, without acl; version 2: FEDAUTH (our audience only); Kerberos later |
| 2026-12-02 | Business Source License 1.1, as hugr-node and tresor-server: production use free, a hosted or managed service for others needs a commercial licence; Apache-2.0 after four years |
| 2026-12-24 | The values go through mssql-extension's whole codec layer, 49 files of the submodule, not 16 and an encoder of our own; text is always UTF-8 (spec 002) |
| 2026-12-24 | The door's first spec ends with OPENQUERY, `EXEC ... AT` and `sqlcmd`; the system catalog for four-part names and SSMS is the next one (spec 002) |
| 2026-12-25 | All T-SQL is read by the PEG grammars; the door never divides or reads a client's text. A batch is `TSQL <literal> [(name := value, ...)]`; `tsql_execute` for a SELECT in a query (spec 004) |
| 2026-12-25 | acl joins through a C++ contract, not hooks named in settings (spec 002) |
| 2026-12-26 | The license grants production use for internal purposes; as a part of a commercial product it needs a commercial license. duckdb-acl with tsql in it needs none until its TDS door is used. hugr-node has its own license |
| 2026-12-25 | The variables of a batch and OUTPUT parameters get a spec of their own, after the door's step 5 |
| 2026-12-27 | The front proxies connections one to one at first; the pool of 2026-11-03 comes later |
