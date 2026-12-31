# The dialect

## The TSQL statement

```sql
TSQL <literal> [(name := value, ...)]
```

The literal holds the T-SQL text: `'...'`, `N'...'` or `$$...$$`. Use `$$` when the text has quotes of its own.

```sql
TSQL 'SELECT TOP 5 * FROM [orders]';
TSQL $$SELECT id FROM orders WHERE amount > @a AND created >= @d$$ (a := 10, d := DATE '2026-12-01');
```

- A variable that is not in the list is error 137.
- It works in other statements: `PREPARE q AS TSQL '...'`, `CREATE TABLE t AS TSQL '...'`.
- A text may hold several statements, with or without `;` between them. As one query DuckDB takes it only when just the last of them
  returns rows. A client of the [server](serving.md) gets a result for each statement.

A client of the server writes plain T-SQL; `TSQL` is for the DuckDB side.

## What it reads

- Queries: CTEs, subqueries, joins, windows, `UNION`, `TOP`, `OFFSET ... FETCH`, `[names]`, `WITH (NOLOCK)`, collations.
- `INSERT`, `UPDATE`, `DELETE`, `MERGE`, `TRUNCATE`.
- `CREATE TABLE` and `CREATE VIEW`, `#temporary` tables.
- `BEGIN`, `COMMIT` and `ROLLBACK TRANSACTION`, `USE`, `SET` options, from a client of the server.
- `ATOMIC` as the first word of a text, from a client of the server: the text is [one transaction](sql-server/recipes.md#all-or-nothing).
- Functions: `ISNULL`, `IIF`, `LEN`, `DATALENGTH`, `CHARINDEX`, `STUFF`, `REPLICATE`, `DATEADD`, `DATEDIFF`, `DATEPART`, `EOMONTH`,
  `GETDATE`, `NEWID`, `STRING_AGG`, `STDEV`, `CHECKSUM_AGG`, `SOUNDEX` and others. A name the dialect does not know is looked up in
  DuckDB, so DuckDB's functions work too.
- `CAST`, `CONVERT` and their `TRY_` forms, with styles: see [Conversions](reference/conversions.md).

What is missing is in [Limitations](reference/limitations.md).

## Where it differs from DuckDB's SQL

The dialect repeats SQL Server where a query would otherwise answer something else without an error:

| | T-SQL here | DuckDB |
| --- | --- | --- |
| `7 / 2` | 3 | 3.5 |
| `7 ^ 2` | 5, exclusive or | 49 |
| `'a' + 'b'` | `ab` | an error |
| `CAST(12.75 AS int)` | 12 | 13 |
| `ORDER BY x` with NULL | NULL first | NULL last |
| `LIKE '[AB]%'` | a set of characters | the characters `[AB]` |
| `AVG` of an `int` | an `int` | a `double` |

Text is UTF-8 and compared by its bytes, so `'A' = 'a'` is false, unless a collation in the query says otherwise.

## Schemas

A schema is the one you write. `dbo` is a schema like any other: `dbo.t` works if the database has a schema `dbo`. DuckDB's own files have
`main`, so there it is `main.t`, or just `t`. Up to 0.1.1
`dbo` also stood for the default schema of a database that has no `dbo`: write `main` there.

A nested schema stands as one name with dots: `[a.b].t` is the table `t` in the schema `b` of `a`.
