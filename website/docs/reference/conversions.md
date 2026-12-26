# Conversions

`CAST`, `CONVERT` and their `TRY_` forms, when written in T-SQL, give SQL Server's answer. The same casts after [`QUACK`](../quack.md) are
DuckDB's.

| | T-SQL | DuckDB |
| --- | --- | --- |
| `CAST(12.75 AS int)` | 12 | 13 |
| `TRY_CAST('1.5' AS int)` | NULL | 2 |
| `TRY_CAST('' AS int)` | 0 | NULL |
| `TRY_CAST('yes' AS bit)` | NULL | true |
| `CAST(CAST(3 AS float) AS varchar(30))` | `3` | `3.0` |
| a `uniqueidentifier` as text | upper case | lower case |
| a time as `datetime2(3)` | rounded to milliseconds | not rounded |

The styles of `CONVERT` work for dates, times, `float`, `money` and bytes: `CONVERT(varchar(10), d, 104)` is `26.12.2026`.

## Without a cast

What is stored without a cast is converted by DuckDB: 12.75 put into an `int` column is 13, where SQL Server stores 12, and a time put into a
`datetime2(0)` column keeps its fraction. Write the cast, or the function you mean:

| | 12.75 | -12.75 |
| --- | --- | --- |
| `CAST(x AS int)` | 12 | -12 |
| `FLOOR(x)` | 12 | -13 |
| `ROUND(x, 0)` | 13 | -13 |
| `QUACK ... trunc(x)` | 12 | -12 |

## Differences that stay

- A `money` column is a `decimal(19,4)`: to `int` it is cut, where SQL Server rounds.
- `datetime` is not rounded to 1/300 of a second, and its text without a style is `2024-02-29 10:20:00.000000`, not `Feb 29 2024 10:20AM`.
- `datetime2(7)` keeps six digits of the second.
- `datetimeoffset` keeps no offset: its text and its time are in UTC.
- Blanks at the end of a text count in `=` and `LIKE`.

The whole list is in [spec 009](https://github.com/hugr-lab/duckdb-tsql/blob/main/specs/009-conversions/spec.md#known-differences).
