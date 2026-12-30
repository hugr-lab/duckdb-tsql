# QUACK

A text that begins with the word `QUACK` is DuckDB's SQL, not T-SQL. It works wherever a T-SQL text does: in `OPENQUERY`,
`EXEC ... AT`, a batch of `sqlcmd`, a parameterized call of a driver.

```sql
-- from SQL Server, over a linked server
SELECT * FROM OPENQUERY(duckdb, 'QUACK SELECT region, count(*) AS n FROM sales.main.customers GROUP BY ALL');
EXEC ('QUACK FROM sales.main.orders SELECT * EXCLUDE (note) WHERE id < ?', 10) AT duckdb;
```

Use it for what T-SQL cannot say - `GROUP BY ALL`, `FROM t SELECT ...`, lists, `read_parquet`, `COPY` - and where you want DuckDB's
rules: `^` is a power, `7 / 2` is 3.5, NULL sorts last, a cast rounds.

## Rules

- `QUACK` is the first word of the text, in any case, after blanks and comments. It holds to the end of the text; T-SQL and DuckDB's
  SQL are not mixed in one.
- **Parameters**: a `?` of `EXEC ... AT` works, and so do `@name` and `$name`. In DuckDB `@` is also the absolute value: write `abs(x)`.
- **Transactions** are begun and ended in T-SQL. `BEGIN`, `COMMIT` and `ROLLBACK` after `QUACK` are refused; the text runs inside of the
  transaction that is open. `ATOMIC QUACK ...` makes the text [one transaction](sql-server/recipes.md#all-or-nothing).
- DuckDB writes to one attached database in a transaction.
- Names are DuckDB's: `main`, not `dbo`.
- `QUACK` gives no new rights.

## Braces in EXEC ... AT

SQL Server's provider reads `{...}` in the text as an escape of its own and fails with error 7215. Write a struct as
`struct_pack(a := 1)`, not as `{'a': 1}`.
