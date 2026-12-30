# Spec 006: metadata for a linked server

- **Status**: implemented
- **Date**: 2026-12-25
- **Author**: hugr lab

## Summary

SQL Server can name a table of DuckDB in a query, `SELECT ... FROM srv.db.main.t`, and pushes joins and aggregates over such
tables to DuckDB as one text. Before that it asks for the table's metadata. The door answers from DuckDB's own views, so a
platform that filters those views filters the answer.

## Problem

Today a linked server reaches DuckDB with a ready text only: `OPENQUERY` and `EXEC ... AT`. A four-part name fails, because
the provider's metadata calls get no answer. So a view or a procedure of SQL Server cannot join its tables with DuckDB's, and
nothing is pushed.

What MSOLEDBSQL19 asks (SQL Server 2025, for each compiled query and table):

| Call | Needed | Without it |
| --- | --- | --- |
| `[db].[sys].sp_tables_info_90_rowset_64 table, schema, type` | yes | 7314: no such table |
| `[db].[sys].sp_columns_100_rowset table, schema, column` | yes | |
| `[db].[sys].sp_check_constbytable_rowset table, schema, NULL, NULL` | may be empty | |
| `[db].[sys].sp_table_statistics2_rowset table, schema, db, NULL, NULL, NULL` | may be empty | |
| `[db].[sys].sp_indexes_100_rowset table, NULL, schema` | asked only if the table says it has bookmarks | |
| `[sys].sp_getschemalock @handle OUTPUT, @version OUTPUT, N'"db"."schema"."table"'` | yes, before each run | the query fails |
| `[sys].sp_releaseschemalock @handle` | yes | |
| `select collationname(0x0904002600)` | no | an error is tolerated |

## Design

### Where the answer comes from

The dialect reads `EXEC [db].[sys].sp_columns_100_rowset ...` already. It now turns a known name of the schema `sys` into a
SELECT over `duckdb_tables()`, `duckdb_views()` and `duckdb_columns()`, instead of a `CALL`:

```text
EXEC [db].[sys].sp_columns_100_rowset @a, @b, @c
  -> SELECT ... FROM duckdb_columns() WHERE database_name = 'db' AND ... ORDER BY 1, 2, 3, 7
```

- Each template is a SELECT in our source; the database and the arguments are put into its tree. Reading one takes 1 ms.
  **Nothing is created in a database**: no macros, no schema `sys`.
- An argument of these procedures, and of those the door answers itself such as `sp_executesql`, is a constant, a number with a minus or a
  variable, as in SQL Server. An expression is error 102: no query runs for an argument.
- The set of names is closed. Another procedure of `sys` stays a `CALL`, and is error 2812 unless a database has it.
- **The door knows no table and no column of an answer.** Names, types and lengths come from the SELECT.
- A missing database is `current_database()`, which a platform answers with its own. Names are compared without case, a NULL argument matches all, as in SQL Server.
- Any attached catalog answers, that of an attached SQL Server too. Two databases of one linked server join in one text.

On 3000 tables of 20 columns each of these views answers in 10 ms.

### The rowsets

The columns are SQL Server's, by name, order and type (15 for a table, 42 for a column, 26 for an index, 8 for a check, 18
for statistics). What is not constant or NULL:

| Rowset | Column | Value |
| --- | --- | --- |
| table | `TABLE_TYPE` | `TABLE` or `VIEW` |
| | `BOOKMARKS` | 0: the provider fetches no row by its address, and does not ask for indexes |
| | `TABLE_VERSION` | see the schema lock |
| | `CARDINALITY` | `estimated_size`, NULL for a view and where a platform hides it |
| column | `DATA_TYPE`, lengths, precision, scale | from the type, see below |
| | `COLUMN_FLAGS`, `IS_NULLABLE` | from the type and NOT NULL |
| | the collation | that of the door, `Latin1_General_100_BIN2_UTF8` |

Indexes, checks and statistics are empty in this spec. A generated column is an ordinary one.

### The type of a column

**Metadata must say what the door sends later.** With `varchar(8000)` in the metadata and `varchar(max)` in the answer
SQL Server fails with error 7346. So one function decides both: `tsql_wire_type(data_type)` takes the text of a DuckDB type and
returns the OLE DB type, length, precision, scale and flags of what the door's row stream makes of it.

| DuckDB | sent as | `DATA_TYPE` |
| --- | --- | --- |
| BOOLEAN; UTINYINT; TINYINT, SMALLINT; USMALLINT, INTEGER; UINTEGER, BIGINT | bit; tinyint; smallint; int; bigint | 11; 17; 2; 3; 20 |
| UBIGINT; HUGEINT; DECIMAL(p,s) | decimal(20,0); decimal(38,0); decimal(p,s) | 131 |
| FLOAT; DOUBLE | real; float | 4; 5 |
| DATE; TIME; TIMESTAMP; TIMESTAMPTZ | date; time(6); datetime2(6); datetimeoffset(7) | 133; 145; 135; 146 |
| TIMESTAMP_S; TIMESTAMP_MS; TIMESTAMP_NS | datetime2(0); datetime2(3); datetime2(7) | 135 |
| UUID; BLOB | uniqueidentifier; varbinary(max) | 72; 128 |
| VARCHAR, lists, structs, enums, intervals | varchar(max) | 129 |
| TSQL_VARCHAR(n); TSQL_NVARCHAR(n) (spec 003) | varchar(n); nvarchar(n) | 129; 130 |
| MSSQL_VARCHAR(n), MSSQL_NVARCHAR(n), n up to 2666 | varchar(3n) | 129 |
| the same, longer | varchar(max) | 129 |
| VARIANT; `sql_variant` | varchar(max); sql_variant | 129; 12 |

**A column of an attached SQL Server is told with room for its text in UTF-8.** Told `varchar(10)`, SQL Server cut the ten
letters of a Cyrillic `varchar(10)` to five, without an error. n bytes of any code page and n UTF-16 units are at most 3n bytes of
UTF-8 (spec 003), and the text of the type is all it takes: it leaves the collation out. `TSQL_VARCHAR(n)` counts bytes of UTF-8
already, so it is told and sent as it is, up to 8000.

A client that did not agree to UTF-8 gets text as `nvarchar`, and is told 130.

`varchar(max)` costs no pushdown: `=`, GROUP BY, ORDER BY, a join and `COUNT(DISTINCT)` on such a column went to DuckDB with
the same texts as with `varchar(8000)`. Reading it is slower, 4 times in one measurement (spec 003).

### Text of the metadata: `TSQL_NVARCHAR(n)`

The provider reads names in a rowset only as `nvarchar`. The door sends DuckDB's text as UTF-8 `varchar` once the client has
agreed to UTF-8, and SQL Server then fails with error 7399. The template says it with a type:

```sql
SELECT table_name::TSQL_NVARCHAR(128) AS "TABLE_NAME", ...
```

- `TSQL_NVARCHAR(n)`, n from 1 to 4000 or `'max'`, is VARCHAR that the door sends as `nvarchar`, whatever was agreed. A second
  modifier `'not null'` marks the column as such in its description.
- The type survives a view, a subquery, a CTE, DISTINCT, GROUP BY, `max` and `coalesce`; an expression (`upper(x)`) gives
  VARCHAR. The common type with VARCHAR is VARCHAR, of two lengths the longer one, without `'not null'`.
- `'not null'` can still be wrong after an outer join. So the door sends such a column in a type that has room for NULL.
- The value is cut to n (spec 003), so it always fits what its description says.
- `TSQL_VARCHAR(n)` is its pair in UTF-8. The family may grow (`TSQL_INT`, `TSQL_DATETIME`, ...) with the client that needs
  the others: this provider reads the numbers of a rowset from DuckDB's own types.
- The name is not `MSSQL_NVARCHAR`: mssql-extension has that one, and two extensions cannot register one name.

### The schema lock

`sp_getschemalock` returns a handle and the version of the table. SQL Server compares it with `TABLE_VERSION` of the compiled
plan and fails with error 7359 when they differ, NULL included.

- **The version is a hash** of the names, types and NOT NULL of the columns, as the one who asks sees them. A changed table
  or changed rights give another version, and SQL Server compiles again. Data does not change it.
- **Nothing is locked.** The handle is a number, and releasing it does nothing. A table changed between the check and the query
  gives an ordinary error, or an answer SQL Server refuses.
- The dialect turns the call into a SELECT of one row, like the others, so a platform sees it. The door returns that row as
  the OUTPUT values of the call. Other procedures' OUTPUT parameters stay unsupported.
- The table comes as text, `"db"."schema"."t"`. The dialect's grammar reads it, as it reads a procedure's name today. So it
  has to be a literal in the statement, and the door writes the argument of the call as one.

### A schema is the one that is written

`srv.db.main.t` is the table `t` in the schema `main`, and `srv.db.dbo.t` needs a schema `dbo` in that database (the owner,
2026-12-30).

- The metadata shows each schema by its own name, and a T-SQL text is run with the names it has. A schema that does not exist is
  error 208 at the door, and 7314 from a linked server.
- **SQL Server adds no `dbo` of its own**: it repeats the name of the query in the metadata calls, the schema lock and the texts it
  pushes. So it is enough that the two agree.
- A platform is not asked. `TdsPlatform::DboSchema` stays in version 8 of the contract, is never called, and goes with the next
  version.
- 0.1.0 read `dbo` as the default schema where the database had none of that name, and showed that schema as `dbo`. One name then had two
  meanings, and `CREATE SCHEMA dbo` changed which table a finished query read. Queries written for it say `main` now.

### Steps

1. The names of schemas - **done**.
2. `TSQL_NVARCHAR`, `tsql_wire_type`, the rowsets, the schema lock, `collationname` - **done**.

## Enforcement & security

- The answers are SELECTs over DuckDB's views, run as the client's own statements. duckdb-acl puts its own list in the place of
  those views, so a client sees the tables and columns it may see. A function of ours that read the catalog would go around it.
- `tsql_wire_type` reads no table. It is a function a platform has to allow.
- The version depends only on what the client sees, so it tells nothing about hidden columns.
- `CARDINALITY` tells the size of a table. Under acl it is NULL, because acl hides `estimated_size`.
- Without a platform a login sees every attached database, as it does today with `duckdb_tables()`.

## Testing

- sqllogictest: `tsql_transpile` of each call; the rowsets through `TSQL 'EXEC ...'` for a table of every type, a view, another
  database, a missing table, names in another case; the version before and after ALTER; the type through a view, a subquery and
  a UNION; a schema `dbo` that is missing, that is there, and that the text itself creates.
- The door's C++ test: the provider's calls in its order with the bytes of its arguments, `nvarchar` for a client that agreed to
  UTF-8, the OUTPUT values, and for every type that `tsql_wire_type` agrees with the header of an answer.
- By hand against SQL Server 2025: `test/clients/linked_server.py`, with four-part names, a join with an aggregate over two
  databases and its plan, 35 types with a value and NULL, a table changed between two runs of one text, a schema `dbo` that
  is missing and one that is there. SQL Server in CI's Docker is possible on linux_amd64; its time is not measured.

**Checked with a throwaway prototype** (SQL Server 2025, MSOLEDBSQL19, macros over DuckDB's live views): a table, a view, a join
with GROUP BY pushed as one text, 26 DuckDB types with a value and NULL, a missing table, a refused lock, a wrong and a NULL
version. UPDATE and DELETE by key arrived as texts and ran, on a key with no row.

**Checked with the code**, by the same SQL Server: the script above, and the tables of a SQL Server attached to DuckDB, with
columns of a code page and of UTF-8.

**Not checked**: everything under acl. Plans with a large local table and no statistics are not measured.

## Differences and limits

- `INSERT INTO srv.db.main.t VALUES ...` opens a server cursor, which the door refuses. That is the DML spec.
- `LIKE` on a four-part name is not pushed: SQL Server fetches the column and compares itself.
- `CONVERT(varchar(40), <datetimeoffset>, 121)` pushed to DuckDB failed with error 7346. Conversions and the types of
  expressions belong to the pushdown spec.
- No statistics: SQL Server guesses.
- `srv.db..t`, without a schema, is error 7313, as between two SQL Servers.
- `EXEC ('...') AT srv` with braces in the text (`{'a': 1}`) fails with 7215: `struct_pack(a := 1)` works.

## Alternatives considered

- **Macros or a schema `sys` in each database**: a platform does not know them, and a client's database is not ours to write in.
- **A C++ function that reads the catalog**: sees physical tables, around the platform.
- **Lists of column names and types in the door**: breaks with each new rowset; a type says the same in the template.
- **`dbo` as a second name of the default schema**, as in 0.1.0, or beside its own name: the same query would mean another table once
  somebody creates a schema `dbo`.
- **`varchar(8000)` for text**: longer text would fail, and nothing is gained.

## Follow-ups

- Keys as indexes, `sys.tables` and the other views, `OBJECT_ID`: with the functions and `sys.*`.
- The rowsets that browse a server in SSMS (`sp_catalogs_rowset2`, `sp_tables_rowset2`, ...).
- Statistics, if a measured plan needs them.
