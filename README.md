# duckdb-tsql

[![CI](https://github.com/hugr-lab/duckdb-tsql/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/hugr-lab/duckdb-tsql/actions/workflows/ci.yml)
[![Documentation](https://img.shields.io/badge/docs-hugr--lab.github.io-blue)](https://hugr-lab.github.io/duckdb-tsql/)
[![DuckDB v2.0.1](https://img.shields.io/badge/duckdb-v2.0.1-blue)](https://github.com/duckdb/duckdb/releases/tag/v2.0.1)
[![License: BUSL-1.1](https://img.shields.io/badge/license-BUSL--1.1-blue)](LICENSE)

T-SQL for DuckDB, in one extension, `tsql`:

- **A dialect.** DuckDB's own parser reads T-SQL into DuckDB's own statements, with SQL Server's answers where DuckDB's would
  silently be others.
- **A TDS server.** SQL Server reads DuckDB as a linked server; `sqlcmd` and the SQL Server drivers connect to it directly.

## Documentation

**[hugr-lab.github.io/duckdb-tsql](https://hugr-lab.github.io/duckdb-tsql/)**

| | |
| --- | --- |
| [Getting started](https://hugr-lab.github.io/duckdb-tsql/getting-started/) | T-SQL in DuckDB, then a server that `sqlcmd` connects to |
| [The dialect](https://hugr-lab.github.io/duckdb-tsql/dialect/), [QUACK](https://hugr-lab.github.io/duckdb-tsql/quack/) | what is read, variables, schemas; DuckDB's own SQL in a place that takes T-SQL |
| [Linked server](https://hugr-lab.github.io/duckdb-tsql/sql-server/linked-server/), [recipes](https://hugr-lab.github.io/duckdb-tsql/sql-server/recipes/) | set up SQL Server, query DuckDB's tables, keep and join the answers |
| [Serving](https://hugr-lab.github.io/duckdb-tsql/serving/), [clients](https://hugr-lab.github.io/duckdb-tsql/clients/), [security](https://hugr-lab.github.io/duckdb-tsql/security/) | logins, certificates, what connects, what a login may do |
| [Functions](https://hugr-lab.github.io/duckdb-tsql/reference/functions/), [settings](https://hugr-lab.github.io/duckdb-tsql/reference/settings/), [types](https://hugr-lab.github.io/duckdb-tsql/reference/types/), [conversions](https://hugr-lab.github.io/duckdb-tsql/reference/conversions/) | the reference |
| [Limitations](https://hugr-lab.github.io/duckdb-tsql/reference/limitations/) | what does not work, and what answers otherwise than SQL Server |
| [Embedding](https://hugr-lab.github.io/duckdb-tsql/embedding/) | tsql built into another extension, which may decide about the clients |

## T-SQL in DuckDB

```sql
CREATE TABLE customers (id INTEGER, name VARCHAR, region VARCHAR, total DOUBLE);
INSERT INTO customers VALUES (1, 'Ann', 'north', 150), (2, 'Bob', 'north', NULL), (3, 'Cid', 'south', 20);

TSQL $$SELECT TOP 2 [name], ISNULL(total, 0) AS total, IIF(total > 100, 'vip', 'regular') AS tier
FROM customers WHERE region = @region ORDER BY total DESC$$ (region := 'north');

-- what a text becomes in DuckDB's SQL
SELECT tsql_transpile('SELECT TOP 5 * FROM [main].[orders] WHERE created >= DATEADD(month, -1, GETDATE())');
```

## DuckDB for SQL Server

In DuckDB, open a server. It always encrypts, so it needs a certificate:

```sql
CREATE SECRET reader (TYPE tsql_login, USER 'reader', PASSWORD '...');
CALL tsql_serve('tds://0.0.0.0:1433', cert := 'cert.pem', key := 'key.pem');
```

> **Every login has all the rights of the DuckDB process**, its files and its other secrets included, unless an extension with
> tsql built in decides about the clients. Read [Security](https://hugr-lab.github.io/duckdb-tsql/security/) before you open a port.

In SQL Server, once it is [a linked server](https://hugr-lab.github.io/duckdb-tsql/sql-server/linked-server/) named `duckdb`:

```sql
SELECT TOP 10 * FROM duckdb.sales.main.orders ORDER BY amount DESC;

SELECT * FROM OPENQUERY(duckdb, 'QUACK SELECT region, count(*) AS n FROM sales.main.customers GROUP BY ALL');

EXEC ('SELECT name FROM sales.main.customers WHERE id = ?', 42) AT duckdb;

-- ATOMIC: all of the text or nothing
EXEC ('ATOMIC DELETE FROM sales.main.totals WHERE day = ?; INSERT INTO sales.main.totals VALUES (?, ?)', @day, @day, @total) AT duckdb;
```

## Status

Young, for DuckDB v2.0.1. To install it from hugr lab's extension repository:

```sql
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY hugr WITH PREFIX 'https://extensions.hugr-lab.com/stable';
INSTALL tsql FROM hugr;
LOAD tsql FROM hugr;
```

Or `INSTALL tsql FROM community; LOAD tsql;`, where a new release appears later.
[Getting started](https://hugr-lab.github.io/duckdb-tsql/getting-started/) has the rest: release candidates, and the archives of the
[releases](https://github.com/hugr-lab/duckdb-tsql/releases).

- **Works**: queries and DML in T-SQL; linked servers (checked with SQL Server 2019, 2022 and 2025); `sqlcmd`, ODBC, go-mssqldb and FreeTDS, tested on
  every change against answers recorded from SQL Server 2025; parameters, prepared statements, transactions, MARS;
  [`ATOMIC`](https://hugr-lab.github.io/duckdb-tsql/sql-server/recipes/#all-or-nothing), a text that runs whole or not at all.
- **Not yet**: `DECLARE`, `IF` and the rest of batch logic, procedures, `CROSS APPLY`, OUTPUT parameters. SSMS shows DuckDB as a
  linked server, but does not work when connected to it directly. Power BI has not been tried, nor Azure SQL Elastic Query against a
  live database.

## Layout

| path | what |
| --- | --- |
| `src/` | the extension: the dialect (tokenizer, grammar delta, rewriter), the T-SQL types and functions, the TDS server |
| `test/sql/` | sqllogictests: parsing (`tsql_transpile`) and execution through the `TSQL` statement |
| `test/cpp/` | C++ tests of what SQL cannot reach |
| `test/clients/` | the real clients, and a linked server by hand |
| [`docs/design.md`](docs/design.md) | the design: dialect, door, authentication, acl and hugr integration, SQL Server recipes, what clients send |
| `website/` | the documentation site (Docusaurus); its versions are made from the release tags |
| `specs/` | one spec per feature: [specs/README.md](specs/README.md) |
| `bench/` | a logging TDS proxy, SQL Server scenarios, Entra and Azure recipes, captures - see [bench/README.md](bench/README.md) |

## Build and test

```sh
git submodule update --init            # duckdb (v2.0.1), extension-ci-tools and mssql-extension
make vcpkg-setup                       # once: openssl and simdutf come from vcpkg
GEN=ninja make
build/release/test/unittest 'test/sql/*'
make test-cpp
scripts/ci/smoke_load.sh               # the built file loads from outside the tree
```

The guide for contributors is [CLAUDE.md](CLAUDE.md).

Platforms: Linux x64 and arm64, macOS arm64, Windows x64 (MSVC and MinGW), as mssql-extension. A tag `vX.Y.Z` that
matches `description.yml` builds and publishes a release.

## License

[Business Source License 1.1](LICENSE): free for your own internal use, in production too. A commercial license is
needed to offer it as a hosted service, or to make it a part of a product that you offer commercially:
[info@hugr-lab.com](mailto:info@hugr-lab.com). duckdb-acl, which contains tsql, needs none as long as its TDS door is not
used; the door is under the same terms there. Each version becomes Apache-2.0 four years after its release. Parts that
come from others keep their licenses and are listed in [NOTICE](NOTICE).
