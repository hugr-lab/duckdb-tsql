# duckdb-tsql

T-SQL for DuckDB: a dialect for DuckDB's PEG parser that parses T-SQL into DuckDB's own AST, and a TDS
server so that SQL Server, Power BI, SSMS and Azure SQL Elastic Query talk to DuckDB as to a SQL Server.

**Documentation**: https://hugr-lab.github.io/duckdb-tsql/, built from [`website/docs/`](website/docs/index.md).

```sql
LOAD tsql;

TSQL $$SELECT TOP 2 [name], ISNULL(total, 0) AS total, IIF(total > 100, 'vip', 'regular') AS tier
FROM dbo.customers WHERE region = @region ORDER BY total DESC$$ (region := 'north');

SELECT tsql_transpile('SELECT TOP 5 * FROM [dbo].[orders] WHERE created >= DATEADD(month, -1, GETDATE())');
```

The door:

```sql
CREATE SECRET reader (TYPE tsql_login, USER 'reader', PASSWORD '...');   -- keeps a scrypt verifier, not the password
CALL tsql_serve('tds://127.0.0.1:1433', cert := 'cert.pem', key := 'key.pem');   -- always encrypted
FROM tsql_connections();                                                         -- who is signed in
FROM tsql_doors();                                                               -- what each door does and did
CALL tsql_stop('tds://127.0.0.1:1433');
```

**Every login has all the rights of the DuckDB instance**, its files and its other secrets included, unless
a platform decides about them (spec 002): serve only people you would give the process itself.

**Status**: a prototype (2026-12). The dialect parses most of T-SQL's query and DML surface (CTEs, subqueries, TOP,
OFFSET/FETCH, MERGE, EXEC). The door is being built ([spec 002](specs/002-tds-door/spec.md)): clients sign in,
send batches and calls with parameters, prepare statements, run transactions and use MARS; a linked server reads by
four-part names (`srv.db.dbo.t`), `OPENQUERY` and `EXEC ... AT`. SSMS needs a system catalog, which is not there yet.
Built against DuckDB v2.0.1.

## Layout

| path | what |
| --- | --- |
| `src/` | the extension: tokenizer (lexical rewrites), dialect (grammar delta), rewriter (functions, variables, collations), entry point |
| `test/sql/` | sqllogictests: parsing (`tsql_transpile`) and execution through the `TSQL` statement |
| `test/cpp/` | C++ tests of what SQL cannot reach |
| `docs/design.md` | the design: dialect, door, authentication, acl and hugr integration, SQL Server recipes, what clients send |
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

Platforms: Linux x64 and arm64, macOS arm64, Windows x64 (MSVC and MinGW), as mssql-extension. A tag `vX.Y.Z` that
matches `description.yml` builds and publishes a release.

## License

[Business Source License 1.1](LICENSE): free for your own internal use, in production too. A commercial license is
needed to offer it as a hosted service, or to make it a part of a product that you offer commercially. duckdb-acl,
which contains tsql, needs none as long as its TDS door is not used; the door is under the same terms there. Each
version becomes Apache-2.0 four years after its release. Parts that come from others under MIT are listed in
[NOTICE](NOTICE).
