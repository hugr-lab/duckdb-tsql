# Spec 008: a linked server in SSMS, nested schemas, Elastic Query

- **Status**: accepted
- **Date**: 2026-12-25
- **Author**: hugr lab

## Summary

SSMS shows the databases, tables and views of DuckDB under a linked server. A table in a nested schema has a four-part name,
`srv.db.[a.b].t`. `EXEC ('... ? ...', @x) AT srv` takes a `decimal`. Elastic Query is proven against a live Azure SQL Database.

The goal is a linked server and Elastic Query: browsing, `EXEC ... AT` and four-part names with pushdown. SSMS connected to the
door itself, and DML by four-part names, are not goals.

## Problem

Measured with SQL Server 2025, SSMS 22.13 and MSOLEDBSQL19 against the door:

- **The tree is empty.** Expanding `Catalogs` calls `sp_catalogs_rowset2`, expanding `Tables` and `Views` also
  `sp_tables_rowset2`. The door has neither.
- **Nested schemas are mixed up.** DuckDB 2.0 has `db.a.b.t`; its views give the last name only, `b`. The metadata looks a table up
  by that name, so with `a.b.t` and `c.b.t` the answer for `b.t` holds the columns of both. `a.main.t` is taken for `dbo.t`. And
  `srv.db.[a.b].t` is not found.
- **A `decimal` parameter of `EXEC ... AT` fails** with error 7213, a literal `1.5` too: before the call the provider asks
  `select @@max_precision`, and the door answers NULL. The other 17 types tried work.
- An unknown `@@name` is NULL without an error, which is how the last point stayed hidden.

## Design

### A nested schema is one name with dots

SQL Server has one place for the schema. There the path stands as one name, its parts divided by dots: `[a.b]` is `b` in `a`.

- **In the metadata** a table's schema is its path, put together from `duckdb_schemas()` by `parent_schema_oid`, and tables,
  views and columns are joined to it by `database_oid` and `schema_oid`, never by the schema's name. This holds for all rowsets of
  spec 006 and for the schema lock.
- **In a query** the dialect turns the schema `[a.b]` into the path `a`, `b` in the tree, wherever a table, a view or a function is
  named. DuckDB's own form, `db.a.b.t`, stays as it is.
- **A schema whose own name has a dot comes first.** If the database has a schema `"a.b"`, that is what `[a.b]` means, and the lists
  leave out what is in `b` of `a`: they never show a name that leads to another table. The nested one is reached as
  `a.b.t` in `OPENQUERY` and `EXEC ... AT`.
- The dialect looks this up as it looks up `dbo` (spec 006), and only for a name with a dot. **Under a platform the name is always a
  path**: DuckDB does not know the platform's catalogs. So a platform's own schema with a dot in its name is listed and not
  reached by `[a.b]`, and without a database `[a.b].t` is read by DuckDB as `a.b.t`: a database `a` comes first.
- A part of the path that has a dot or a quote itself is quoted in it: `[a."x.y"]`.
- `dbo` is the default schema at the top level only.
- A path longer than 128 characters is left out of the lists: `sysname` has no room for it.

### The rowsets of the tree

Templates as in spec 006: SELECTs over DuckDB's views, nothing created in a database.

| Call | Asked by | Columns | From |
| --- | --- | --- | --- |
| `[sys].sp_catalogs_rowset2` | SSMS, `sp_catalogs` | 2 | `duckdb_databases()` without the internal ones |
| `[db].[sys].sp_tables_rowset2 schema, type` | SSMS, `sp_tables_ex` | 9 | `duckdb_tables()`, `duckdb_views()` |
| `[db].[sys].sp_columns_100_rowset2 schema, column` | `sp_columns_ex` | 42, those of `sp_columns_100_rowset` | `duckdb_columns()` |
| `[sys].sp_provider_types_100_rowset type, best_match` | `sp_columns_ex` | 21 | a constant list |

- The columns are SQL Server's, by name, order and type, and so is the order of the rows.
- `TABLE_TYPE` is `TABLE` or `VIEW`. DuckDB's internal views are left out: `System Tables` and `System Views` are empty in SSMS.
- The provider types are SQL Server's own rows for the values of `DATA_TYPE` that `tsql_wire_type` can return: 27 of its 30, without
  `money`, `smallmoney` and `xml`.
- Dates and descriptions are NULL: `DATE_CREATED` too, which SQL Server declares NOT NULL.

### `@@max_precision` and unknown names

`@@max_precision` is 38, a `tinyint`. An `@@name` the dialect does not know is error 137, as in SQL Server.

### Elastic Query

Nothing is added to the code by this spec. The texts of the capture run: the prefix of nine SET, `convert`, LIKE with COLLATE,
`MAX`. The shape of `sp_execute_remote`, `sp_executesql N'EXEC sp_executesql @P1'`, runs through the door with one text, two
statements and parameters of its own. What is missing is a proof with the real client.

### Rows for `EXEC ... AT`

SQL Server sends no set of rows to another server: a table variable is error 137 as `?` and error 7380 as a parameter of
`sp_executesql`. JSON does it, with no code of ours:

```sql
DECLARE @j nvarchar(max) = (SELECT id, name, amount FROM @rows FOR JSON PATH, INCLUDE_NULL_VALUES);
EXEC ('QUACK INSERT INTO t FROM (SELECT unnest(from_json(?::JSON,
  ''[{"id":"INTEGER","name":"VARCHAR","amount":"DECIMAL(18,4)"}]''), recursive := true))', @j) AT srv;
```

The same text as the source of a MERGE works. 10 000 rows of three columns took 0.2 s, 100 000 took 1.0 s, on one machine. For more,
DuckDB reads SQL Server itself, attached with mssql-extension. The recipe goes to `docs/design.md`, with a test.

### Steps

1. `@@max_precision`, error 137, nested schemas in the metadata and in queries. **Built.**
2. The rowsets of the tree, and the recipe for rows. **Built.**
3. Elastic Query against a live Azure SQL Database. Needs paid resources and a door with a trusted certificate on a public
   address: with the owner's go-ahead, and removed afterwards.

## Enforcement & security

- The lists are DuckDB's views, so a platform that filters those filters the tree. A client without a platform sees every attached
  database, as today.
- A nested schema is no way around a right: the dialect hands the platform a path, the same as for `db.a.b.t`.
- Fixing the lookup closes a leak of its own: the columns of `c.b.t` no longer stand in the answer for `a.b.t`.
- The constant list and `@@max_precision` tell nothing about the data.

## Testing

- sqllogictest: each new call by its transpiled text and through `TSQL 'EXEC ...'`; two nested schemas with the same last name, `a.main`, a
  schema with a dot beside a nested one, names in another case; `[a.b]` in SELECT, a join, INSERT, UPDATE, DELETE, CREATE and a
  function; the version of a table when its namesake changes; `@@max_precision`; an unknown `@@name`.
- C++: the calls with the bytes the provider sends; under the test's platform `[a.b]` is a path.
- By hand against SQL Server 2025, in `test/clients/linked_server.py`: `sp_catalogs`, `sp_tables_ex`, `sp_columns_ex`, a nested table by its
  four-part name with a filter pushed, `EXEC ... AT` with a parameter of every type, rows as JSON.
- SSMS itself: on a Windows machine, with a screenshot of the tree (`bench/ssms/`). Done on 2026-12-26 with SSMS 22.13, SQL Server 2025
  and the Windows build of step 2. Needs the owner's go-ahead for the machine.

**Measured before this spec**: what SSMS and the four procedures send, over a linked server that leads back to its own server; the
path by oids, for DuckDB's databases and for an attached SQL Server, 8 ms against 5 ms on 3000 tables of ten columns.

**Not checked**: duckdb-acl. Its source fills `parent_schema_oid` for nested schemas; the join has not been run against it, nor has
`duckdb_databases()`.

## Differences and limits

- OUTPUT parameters of `EXEC ... AT` wait for the spec of variables.
- `INSERT #t EXEC (...) AT srv` needs `sp_serveroption 'srv', 'remote proc transaction promotion', 'false'`: SQL Server asks for a
  distributed transaction otherwise.
- `sp_primarykeys` and `sp_foreignkeys` stay errors: the tree does not ask for them.
- Under a platform a schema with a dot in its own name is not reached by T-SQL.
- A connection of SSMS to the door itself stays unsupported. It takes about a hundred objects of `sys`, `SERVERPROPERTY`,
  variables, `IF`, temporary tables and `INSERT ... EXEC`.

## Alternatives considered

- **The last name alone, as today**: two schemas answer to it.
- **Another divider, `a/b` or `a__b`**: a dot is how DuckDB and duckdb-acl write a path.
- **A nested schema before one with a dot**: a flat schema has no other name in T-SQL, a nested one has.
- **A server cursor for INSERT** (`sp_cursoropen`, one `sp_cursor` for each row): a call for a row; `EXEC ... AT` does it in one.

## Follow-ups

- The contract with a platform may learn to say whether a name with a dot is one schema.
- Keys, if a client needs them.
