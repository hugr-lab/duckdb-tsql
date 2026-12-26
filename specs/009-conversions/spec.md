# Spec 009: conversions as SQL Server does them

- **Status**: implemented
- **Date**: 2026-12-26
- **Author**: hugr lab

## Summary

`CAST(12.75 AS int)` is 12 in SQL Server and 13 in DuckDB. This spec makes the conversions between numbers, texts and times give SQL
Server's answer where DuckDB silently gives another one, and names the differences that stay.

## Problem

About 3400 queries were sent through a linked server and compared with SQL Server 2025, then 90 conversions one by one
(2026-12-26). SQL Server pushes conversions in the select list, in WHERE and in GROUP BY, so the difference reaches the rows chosen
and the groups, without an error:

| Expression | SQL Server | DuckDB |
| --- | --- | --- |
| `CAST(12.75 AS int)`, of a `float` too | 12 | 13 |
| `CAST(CAST(255.9 AS float) AS tinyint)` | 255 | an error |
| `CAST(CAST(12.5 AS money) AS int)` | **13** | 13 |
| `TRY_CAST('1.5' AS int)`; `'1e3'`, `'0x1F'`, `'1_000'` | NULL | 2; 1000, 31, 1000 |
| `TRY_CAST('' AS int)`; as `float`, `money`, `bit` | 0 | NULL |
| `TRY_CAST('' AS decimal(5,2))` | NULL | NULL |
| `TRY_CAST('1e3' AS decimal(9,2))` | NULL | 1000.00 |
| `TRY_CAST('1,234.5' AS money)`, `'$5'` | 1234.5, 5 | NULL |
| `TRY_CAST('nan' AS float)`, `'inf'` | NULL | nan, inf |
| `TRY_CAST('yes' AS bit)`; `'2'` | NULL; 1 | true; NULL |
| `CAST(CAST(3 AS float) AS varchar(30))` | `3` | `3.0` |
| the same of `1e0 * 10 / 3`; of 1234567 | `3.33333`; `1.23457e+006` | `3.3333333333333335`; `1234567.0` |
| `CAST(CAST(1.2345 AS money) AS varchar(30))` | `1.23` | `1.2345` |
| a `uniqueidentifier` as text | upper case | lower case |
| `.00977` seconds as `datetime2(3)` | `.010` | `.00977`, cut to `.009` when sent |
| `GROUP BY CAST(x AS datetime2(0))` of `00.1` and `00.2` | one group | two |

Others fail aloud: a number or a `time` to `datetime`, `datetimeoffset` to `time`, `binary` to a number. A column of DuckDB with NaN or
infinity, which SQL Server does not have, breaks the linked server's query with error 7339 that names neither the column nor the
reason.

## Design

The dialect does not know the types when it reads a cast. As for `/` (spec 007) and the styles of CONVERT (spec 003), it puts a function
**under** the cast, which learns the type when it is bound and becomes DuckDB's own expression, or its argument, where that is enough:

    CAST(x AS int)          CAST(tsql_whole(x, 'int') AS INTEGER)
    TRY_CAST(x AS int)      TRY_CAST(tsql_whole(x, 'int', true) AS INTEGER)

The cast above it still checks the range. The type's name is for the bytes, of which `int` takes the last four and `bigint` eight, and for the
error.

### To whole numbers: `tsql_whole`

- a whole number: x itself, so the function costs nothing;
- `decimal`, `real`, `float`: `trunc(x)`;
- a text: blanks, a sign, blanks and digits. Empty or blank is 0, a sign alone too. Anything else is error 245 (8114 for `bigint`), and NULL under
  TRY_;
- `binary`: its last bytes as a number, high byte first;
- **`money` rounds** in SQL Server. DuckDB has it as `decimal(19,4)`, and the metadata tells such a column as `decimal`, so a column is cut.
  Under a written `CAST(... AS money)` the dialect leaves the function out, and DuckDB's cast rounds.

### To `bit`, `decimal`, `float` and `money`

A number is what it is today. A text goes through `tsql_number_text(x, 'type')`: empty is 0, except for `decimal`, where it is an error. An
exponent is for `float` and `real` only, with `e` or `d`, and what is too large for them is an error and not infinity. `inf`, `nan` and `_` are
refused. `money` takes `$` and commas anywhere before the point. `bit` takes `true`, `false` and whole numbers. The errors have SQL Server's
numbers: 8114, 235 for `money`, 293 for `smallmoney`.

### To text: `tsql_format`, which already applies the styles

Without a style it is `tsql_format(x)`, since style 0 of a date is another text, and gives

- `float` and `real`: 6 digits, an exponent of three digits outside of 1e-4 .. 1e6; styles 1, 2 and 3 with 8, 16 and 17 digits, 126 with 16 (8 for
  `real`). SQL Server rounds 17 digits once more, half away from zero, and so do we;
- `money`, only under a written cast to it, by `tsql_money_text(x, style)`: 2 decimals; 4 with the styles 2 and 126; commas with any other style;
- `uniqueidentifier`: upper case;
- `datetime2` and `time`: six digits of the second, as with style 121 and as the metadata declares the columns.

A text of a number or a `uniqueidentifier` that is longer than the type is an error, and NULL under TRY_, where a text or a date is cut. So these
functions return a type of their own, `TSQL_WHOLE_TEXT`, which the casts know.

The dialect writes the function only for `varchar`, `nvarchar`, `char` and `nchar`. DuckDB's `VARCHAR` in `QUACK` stays DuckDB's.

### The precision of a time: `tsql_time_scale(x, n)`

`datetime2(n)`, `datetimeoffset(n)` and `time(n)` with n under 6 round to n digits, `smalldatetime` to the minute. A `time` never passes
midnight: `23:59:59.9999` as `time(3)` is `23:59:59.999`, while a `datetime2(3)` goes to the next day. With 6 and 7 there is no
function, nor around a literal that has no more digits than the type.

### Conversions that are missing

`tsql_datetime(x)` under a cast to `datetime` or `smalldatetime` takes a number (days since 1900-01-01) and a `time` (on that day), and
`tsql_time(x)` under a cast to `time` takes a `datetimeoffset`, whose time is the one in UTC here. Anything else they give back as it is
when the query is bound. SQL Server allows a number for these two types only.

### NaN and infinity

The door ends the answer with an error that names the column: `Column 'x' holds NaN, which SQL Server has no value for`. NULL in
its place would be a silent change of the data.

Seen from SQL Server 2025 over a linked server (2026-12-26): error 50000 with that text, which `TRY ... CATCH` catches. In a query over
four-part names the column has the name SQL Server gave it (`Col1003`); in `OPENQUERY` and `EXEC ... AT` its own. A value far down a large table
ends an answer whose first rows have been delivered.

### What it costs a query over an attached database

DuckDB offers a query to an attached database as it is parsed, and a function of ours anywhere in it withdraws the offer (spec 007).

- In the select list nothing changes: these functions stand outside of the inner query, as the other types do.
- In WHERE, GROUP BY, ORDER BY and JOIN a cast to a number or to text puts a function inside. `WHERE CAST(k AS bigint) = 5` over
  an attached SQL Server is then no longer offered as a whole, even where `k` is an `int` and nothing would differ, because the type is
  known only later.
- A literal is converted while the query is parsed, as the dates of spec 003 are. There is no function either where the query casts to a whole
  number, a `bit` or `money` first: `CAST(CAST(x AS int) AS bigint)`.

What the functions cost, over ten million rows with one thread: nothing for whole numbers, 0.2 to 0.5 ns a value for `decimal` and `float` to
`int`, 0.6 ns for a text to `int`, 6 to 7 ns for a text to `float` and `decimal`, where DuckDB's own cast takes 13 to 18 ns.

## Enforcement & security

The functions read values only. Under a platform (acl) they have to be allowed, as `tsql_divide` is.

## Testing

- sqllogictests for every row of the table above, NULL, both signs, the limits of each type, and TRY_ beside the plain form.
- `tsql_transpile` for what each cast becomes, and that a query with literals only has no function in it.
- `test/clients/pushdown_queries.sql`: a query for each pair of types, in the select list, in WHERE and in GROUP BY, recorded from SQL
  Server 2025.
- The run of 3400 queries once more, by hand. Done over DuckDB's tables: of 896 general queries 6 differ, 17 before; of 2540 with each type 278,
  369 before.
- The time of a cast of a whole number, a `decimal`, a `float` and a text column against DuckDB's, before and after.

## Steps

1. Whole numbers, and texts to numbers. **Built**: 75 texts in ten types compared with SQL Server 2025 one by one, and 401 queries through a linked
   server.
2. Numbers and `uniqueidentifier` to text. **Built**: 416 conversions compared with SQL Server 2025 one by one, and 413 queries through a linked
   server. A `float` as text takes 130 ns a value where DuckDB's cast takes 40 to 60, a `uniqueidentifier` 60 for 14, a `datetime2` 50 for 30.
3. The precision of times, the missing conversions, NaN. **Built**: 393 conversions compared with SQL Server 2025 one by one, and 419 queries
   through a linked server. Rounding a `datetime2` takes about 1 ns a value.

## Known differences

- A `money` column is a `decimal(19,4)`: to `int` it is cut, not rounded, and its text has 4 decimals. `/` and AVG of it have 6 decimals.
- `datetime` is DuckDB's TIMESTAMP: not rounded to 1/300 of a second, its text without a style is ISO and not `Feb 29 2024 10:20AM`, and
  `CAST(datetime AS int)` is an error.
- The text of a `datetime2(3)` has six digits, not three: a value does not know its precision.
- `datetime2(7)` keeps microseconds, so `=` with a TIMESTAMP_NS column misses the rest. TIMESTAMP_NS ends in 2262, and a comparison with
  `'9999-12-31'` would fail.
- `datetimeoffset` keeps no offset; its text and its time are in UTC.
- Only a written cast rounds a time: a value put into a `datetime2(0)` column or variable keeps its microseconds. The seventh digit of a text is cut.
- The first and the last day of `datetime` and `smalldatetime` are checked for a number on the way to `datetime` only. A `time` to `datetime2` or
  `datetimeoffset` is an error.
- The door looks for NaN in columns of `float` and `real`, not within a `sql_variant`.
- Only the blank counts as one around a number: SQL Server takes a tab or a no-break space before a `float`, and a line's end after `money`. Of
  the currency signs only `$` is taken. `money` holds more digits than SQL Server's, whose limit is 922337203685477.5807.
- A text too large for `int` and its like is error 245, not 244 or 248.
- CONCAT and other functions that take any type make DuckDB's text of a number: only a written cast is SQL Server's.
- Styles 128 and 129 of a `float`, made for old XML, are style 0. A number below 2.2e-308 is one here and 0 in SQL Server.
- A `sql_variant` is converted by DuckDB, which rounds. So is what no cast is written for: a `decimal` put into an `int` column
  (`docs/design.md`, section 7, says what to write instead).
- A text `10:20:29.999` as `smalldatetime` is 10:20, not 10:21. `TRY_CAST` of a `time` to `date` is NULL, not an error. A long `varbinary(max)` to a
  whole number gives its last bytes, where SQL Server fails.
- Numbers other than whole ones, and dates, to `varbinary` stay an error.
- `uniqueidentifier` in `<`, `>`, MIN and MAX has DuckDB's order (spec 007).

## Alternatives considered

- **`CAST(trunc(x) AS int)` written by the dialect**: every word is DuckDB's, and an attached database could be offered it, but `trunc` of a
  text is an error, and the type is not known.
- **Replacing DuckDB's casts for the whole database**: would change `QUACK` and every other connection.
- **Leaving it as a difference**: a query answers with other rows without an error, which is what this project repeats SQL Server's
  behaviour for.

## Decisions

By the owner, 2026-12-26: casts in conditions give SQL Server's answer, at the price above; the text of `float` has 6 digits, for T-SQL's text
types only; NaN is an error that names the column. What is stored without a cast keeps DuckDB's rule, and the documentation says so.
