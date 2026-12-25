# Spec 001: the tsql extension - a T-SQL dialect and a TDS door, on its own or under acl

- **Status**: accepted (the dialect is a prototype; the door is spec 002). Spec 004 replaces the marker
  `TSQL <batch>`, spec 002 the hooks
- **Date**: 2026-12-02
- **Author**: hugr-lab

## Summary

One DuckDB extension, `tsql`, with two halves. The **dialect** parses T-SQL into DuckDB's own AST: a grammar
delta on DuckDB's PEG parser, used by a batch that starts with the marker `TSQL`. The **door** is a TDS server
that lets SQL Server (as a linked server), SSMS, sqlcmd, Azure SQL Elastic Query and Power BI talk to DuckDB as
to a SQL Server. The extension serves on its own, as quack does; duckdb-acl joins through hooks named in
settings, so the same build serves a single node and a hugr cluster. The full design is
[docs/design.md](../../docs/design.md); this spec records the decisions the repository starts from.

## Problem

SQL Server cannot load anything into its own process, so DuckDB and DuckLake reach it only from outside:

- **A linked server.** Four-part names let SQL Server's distributed optimizer push parts of a plan to the remote
  side; OPENQUERY and `EXEC (...) AT` run whole statements there. Both speak TDS and T-SQL.
- **Microsoft tools.** SSMS, sqlcmd, Power BI, Elastic Query and SQL Server Agent know SQL Server, Azure SQL and
  Fabric, and nothing else.
- **Automation.** Agent jobs and triggers (through a transactional outbox) write to DuckLake.

## Design

**The dialect** (implemented as a prototype, `src/`):

- A tokenizer of lexical rewrites (`[name]`, `@v`, `#t`, `0x..`) with offsets mapped back to the source; a grammar
  delta (`TOP`, `CONVERT`, `EXEC`, optional `INTO`/`FROM`, T-SQL types); a rewriter on the AST (TOP after ORDER BY,
  variables to parameters, collations, function mappings).
- The functional target is the T-SQL surface of the Fabric Data Warehouse, UTF-8 `varchar` with
  `Latin1_General_100_BIN2_UTF8`, so nothing is converted on the wire.
- SQL Server's behaviour is repeated only where a query would silently answer something else. NULL sorts as the lowest value
  (`ORDER BY` and windows). `float` is DOUBLE and `tinyint` UTINYINT. Text is UTF-8 compared by its bytes, without padding, and
  `nvarchar` is the same VARCHAR.
- `sql_variant` is DuckDB's VARIANT under that name: a value keeps its type. What VARIANT does not know (money, datetime,
  varchar or nvarchar) becomes the nearest type, and values of different types sort as DuckDB sorts them.
- `tsql_transpile(text)` shows the DuckDB SQL a T-SQL text becomes.

**The door** (planned):

- `tsql_serve(uri, cert, key)` / `tsql_stop(uri)`; TLS is mandatory (TDS 7.4 with TLS inside PRELOGIN first, TDS 8
  later).
- The TDS codec comes from hugr-lab/mssql-extension as a git submodule, of which tsql compiles 16 duckdb-free files;
  the server half (PRELOGIN answers, LOGIN7, the token writer, RPC parsing, TLS as a server) is tsql's own. A
  loadable's symbols are private, so mssql and tsql load together.
- **Authentication in the door, acl through hooks** (design 4.2-4.4):
  - SQL logins from `tsql_login` secrets that hold a verifier, in any secret storage (tresor's included);
  - FEDAUTH tokens (MSAL through FEDAUTHINFO, or a token in LOGIN7), our audience only;
  - `tsql_connect_function`, `tsql_statement_function`, `tsql_disconnect_function`: acl opens its session on
    connect and prefixes every statement with `ACL SESSION '<h>'`; without hooks a login gets the instance's own
    rights.
- **Versions**: 1 - SQL logins, done when a linked server with a SQL login mapping reads through the door and SSMS
  and sqlcmd connect, without acl; 2 - FEDAUTH; Kerberos later.

## Enforcement & security

- Credentials reach the hooks as bound parameters, never as SQL text; a password never reaches a hook.
- A failed login answers error 18456 without its reason; the reason goes to the log (and acl's audit).
- Without hooks the door is for a trusted single node; under acl, acl's serve function installs the hooks and
  refuses an instance a client could step out of.

## Testing

- sqllogictests: `tsql_parse.test` (what T-SQL becomes), `tsql_exec.test` (batches run), `tsql.test` (the
  extension loads).
- `scripts/ci/smoke_load.sh`: the built file loads from outside the tree and runs a `TSQL` batch.
- The bench (`bench/`): a logging TDS proxy in front of SQL Server 2025 records what clients send; the door's
  criteria run there.

## Alternatives considered

- **A separate parser producing SQL text** (sqlglot-like): two grammars to keep in step and a text round trip; the
  PEG grammar delta yields DuckDB's AST directly.
- **A session-level `SET dialect`**: the marker per batch keeps the choice visible in the text and lets acl's prefix
  cover it.
- **A separate codec repository**: mssql-extension as a submodule with a file list is no change on mssql's side.
- **The door only under acl**: the extension must serve a single node too, as quack does.

## Follow-ups

- Spec 002: the door, version 1 (SQL logins, SQL_BATCH and RPC, the linked server, SSMS, sqlcmd).
- The acl addenda (design 5): the hooks, the pseudo-issuer `local`, the dialect in the prefix tail.
- CROSS APPLY; the P0 function shims of the catalog.
