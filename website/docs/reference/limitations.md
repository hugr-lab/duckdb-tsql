# Limitations

## T-SQL that is not read yet

An error, never another answer:

- Batch logic: `DECLARE`, `SET @a = ...`, `IF`, `WHILE`, `BEGIN TRY`, `PRINT`. Pass values as parameters.
- `CREATE PROCEDURE`, `CREATE FUNCTION`, triggers.
- `SELECT ... INTO`. `CREATE TABLE t AS SELECT ...` works, and so does `SELECT INTO` in SQL Server
  [over a linked server](../sql-server/recipes.md#keep-an-answer-in-a-new-table).
- `CROSS APPLY` and `OUTER APPLY`; `QUACK` has `LATERAL`.
- The `OUTPUT` clause, OUTPUT parameters, `FOR JSON`, `FOR XML`, `OPENJSON`.
- `UPDATE c SET ... FROM t c` and `DELETE c FROM t c` by an alias: write the table's name.
- `TOP n PERCENT` with `*` cannot be ordered by a position (`ORDER BY 2`): write the name of the column.
- `ROUND(x, n, 1)`, `FORMAT`, `OBJECT_ID`, the views of `sys`.
- More than some 500 to 1000 tables in one `FROM`, joins or `EXCEPT`s in a row, levels of parentheses, or queries inside of one another: DuckDB's `max_expression_depth`,
  1000 by default. `UNION ALL` is not limited. For a client of a door a larger value of the setting does not hold.
- Savepoints and the isolation level SERIALIZABLE: DuckDB has neither.

## Other answers than SQL Server's

- `<`, `>`, `MIN`, `MAX` and `TOP ... ORDER BY` of a `uniqueidentifier` use DuckDB's order.
- [Conversions](conversions.md#differences-that-stay) and [pushed queries](https://github.com/hugr-lab/duckdb-tsql/blob/main/specs/007-pushdown/spec.md#known-differences)
  have lists of their own.

## Clients

- SSMS, and other tools that read SQL Server's system catalog, do not work when connected to DuckDB itself.
- `INSERT` into a four-part name of a linked server is refused, since SQL Server opens a cursor for it. Use `EXEC ... AT`.
- No distributed transactions.
- No bulk copy, no table-valued parameters, no server cursors.

## Platforms

Linux x64 and arm64, macOS arm64, Windows x64. There is no build for WebAssembly: the door needs sockets.
