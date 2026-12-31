# Recipes for a linked server

All of them were run from SQL Server 2025. `duckdb` is the [linked server](linked-server.md), `sales` a database attached in DuckDB.

## Keep an answer in a new table

`EXEC` cannot stand in FROM, so `SELECT * INTO t FROM (EXEC ... AT ...)` is a syntax error. `OPENQUERY` can:

```sql
SELECT * INTO dbo.totals
FROM OPENQUERY(duckdb, 'QUACK SELECT customer_id, sum(amount) AS total
                        FROM sales.main.orders GROUP BY ALL');
```

The columns get their types from DuckDB. A `VARCHAR` becomes `varchar(max)`; for another length say
`CAST(name AS varchar(100)) AS name` in the outer list.

From a table a four-part name is enough: `SELECT * INTO dbo.t FROM duckdb.sales.main.orders WHERE id < 10`.

## Keep an answer of EXEC ... AT, with parameters

The table must be there:

```sql
CREATE TABLE #orders (id int, amount decimal(9,2));

INSERT INTO #orders
EXEC ('QUACK SELECT id, amount FROM sales.main.orders WHERE id < ?', 10) AT duckdb;
```

This needs the option `remote proc transaction promotion` set to `false`, once for the linked server; otherwise it is the error
`Distributed transactions are not supported`. A `ROLLBACK` around it takes back the rows in SQL Server, not what the statement
changed in DuckDB.

## Join an answer

```sql
SELECT c.name, r.total
FROM dbo.customers c
LEFT JOIN OPENQUERY(duckdb, 'QUACK SELECT customer_id, sum(amount) AS total
                             FROM sales.main.orders GROUP BY ALL') r
  ON r.customer_id = c.id;
```

DuckDB makes the groups, SQL Server joins the result. The whole answer comes over the network, so filter and group inside of the text.

An answer of `EXEC ... AT` goes into a temporary table first, as above, and is joined from there.

## Ask only for the rows you have keys for

The keys go as one text parameter:

```sql
CREATE TABLE #orders (id int, amount decimal(9,2));

DECLARE @ids varchar(max) = (SELECT STRING_AGG(CAST(id AS varchar(max)), ',') FROM dbo.wanted);

INSERT INTO #orders
EXEC ('QUACK SELECT id, amount FROM sales.main.orders
       WHERE id IN (SELECT unnest(string_split(?, '','')::INTEGER[]))', @ids) AT duckdb;

SELECT w.name, o.amount FROM dbo.wanted w JOIN #orders o ON o.id = w.id;
```

With an empty `dbo.wanted`, `@ids` is NULL and no row comes back.

## Send rows to DuckDB

SQL Server sends no table variable to another server, but a parameter takes JSON. DuckDB unfolds it by the types written beside it:

```sql
DECLARE @j nvarchar(max) = (SELECT id, name, amount FROM dbo.source FOR JSON PATH, INCLUDE_NULL_VALUES);

EXEC ('QUACK INSERT INTO sales.main.target FROM (SELECT unnest(from_json(?::JSON,
  ''[{"id":"INTEGER","name":"VARCHAR","amount":"DECIMAL(18,4)"}]''), recursive := true))', @j) AT duckdb;
```

The same source works in a `MERGE`. 100 000 rows of three columns took about a second on one machine; a request is at most
[`tsql_max_request_size`](../reference/settings.md). For more, let DuckDB read SQL Server itself, with the
[mssql extension](https://hugr-lab.github.io/mssql-extension/).

## All or nothing

Several statements in one text are separate: when the second fails, the first one stays, and a `ROLLBACK` in SQL Server does not reach
DuckDB. With `ATOMIC` as its first word the text is one transaction:

```sql
BEGIN TRY
  EXEC ('ATOMIC QUACK DELETE FROM sales.main.target WHERE id < ?;
         INSERT INTO sales.main.target FROM sales.main.staging', 10) AT duckdb;
END TRY
BEGIN CATCH
  SELECT ERROR_MESSAGE();   -- DuckDB has undone both
END CATCH;
```

- `ATOMIC` stands before T-SQL or before [`QUACK`](../quack.md). Any error, a cancel or a lost connection undoes the text.
- The text has no `BEGIN`, `COMMIT` or `ROLLBACK` of its own.
- It writes to one attached database, as every transaction of DuckDB. Files that `COPY` has written and what was sent to other servers
  stay.
- If the client has a transaction open already, the text runs inside of it, and an error leaves only `ROLLBACK` for all of it.

## Write and convert

A value stored without a cast is converted by DuckDB, which rounds where SQL Server cuts. Say it in the statement:

```sql
EXEC ('INSERT INTO sales.main.t (qty) SELECT CAST(amount AS int) FROM sales.main.s') AT duckdb;    -- 12.75 becomes 12
EXEC ('INSERT INTO sales.main.t (qty) SELECT ROUND(amount, 0) FROM sales.main.s') AT duckdb;       -- 13
EXEC ('QUACK INSERT INTO sales.main.t (qty) SELECT trunc(amount) FROM sales.main.s') AT duckdb;  -- 12
```

More in [Conversions](../reference/conversions.md).
