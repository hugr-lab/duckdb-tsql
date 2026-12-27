# Types

What a client of the door gets for each type of DuckDB, and what SQL Server is told of a linked table's column:

| DuckDB | SQL Server |
| --- | --- |
| BOOLEAN | `bit` |
| UTINYINT | `tinyint` |
| TINYINT, SMALLINT | `smallint` |
| USMALLINT, INTEGER | `int` |
| UINTEGER, BIGINT | `bigint` |
| UBIGINT; HUGEINT | `decimal(20,0)`; `decimal(38,0)` |
| DECIMAL(p,s) | `decimal(p,s)` |
| FLOAT; DOUBLE | `real`; `float` |
| DATE; TIME | `date`; `time(6)` |
| TIMESTAMP | `datetime2(6)` |
| TIMESTAMP_S; TIMESTAMP_MS; TIMESTAMP_NS | `datetime2(0)`; `datetime2(3)`; `datetime2(7)` |
| TIMESTAMPTZ | `datetimeoffset(7)`, in UTC |
| UUID | `uniqueidentifier` |
| BLOB | `varbinary(max)` |
| VARCHAR | `varchar(max)` in UTF-8 |
| `varchar(n)` or `nvarchar(n)` of a SQL Server attached with the extension mssql | `varchar(3n)` in UTF-8, over 8000 `varchar(max)` |
| lists, structs, maps, enums, intervals, VARIANT | `varchar(max)`, as text |

- A client that did not agree to UTF-8 gets text as `nvarchar`.
- A value that the type of SQL Server cannot hold fails the query: a date after the year 9999, NaN, infinity.

## The length of text

DuckDB drops the n of `VARCHAR(n)`. A cast in T-SQL keeps it: `CAST(name AS varchar(100))` is cut to 100 bytes and is sent as
`varchar(100)`. In DuckDB's own SQL the type is `TSQL_VARCHAR(n)`, and `TSQL_NVARCHAR(n)` for `nvarchar`:

```sql
CREATE VIEW customers_v AS SELECT id, name::TSQL_VARCHAR(100) AS name FROM customers;
```

A column of a table stays VARCHAR when T-SQL creates it as `varchar(n)`: no length is checked on a write.
