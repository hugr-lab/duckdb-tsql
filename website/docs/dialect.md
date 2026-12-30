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

## What `dbo` means

SQL Server's users write `dbo`; DuckDB's default schema is `main`. So `dbo.t` is, in this order:

1. the schema `dbo` of the database, if it has one;
2. the default schema of the database, `main` in DuckDB's own files.

Creating a schema `dbo` therefore changes what `dbo.t` means: the tables of `main` are then reached as `main.t`.

A nested schema stands as one name with dots: `[a.b].t` is the table `t` in the schema `b` of `a`.
