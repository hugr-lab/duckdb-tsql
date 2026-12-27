# 003 - varchar(n): the length of text

Status: implemented

## Problem

DuckDB drops n of `VARCHAR(n)`: a result column says only VARCHAR, so the door has to send `varchar(max)`, and
`CAST(x AS varchar(3))` does not cut.

## Design

- **`TSQL_VARCHAR(n)`** carries n (1 to 8000, bytes of UTF-8) in the type; `'max'` states no length.
- **Casts** do what SQL Server 2025 does (measured 2026-12-24): text, dates and times are cut, by whole characters;
  tinyint, smallint and int become `*`; the other types fail (TRY_CAST gives NULL).
- **Common type** (UNION, CASE, COALESCE, comparisons): the longer length; with a plain VARCHAR, VARCHAR. Without the
  rule DuckDB takes one of the two types and the cast loses text: `a = 'abcdefgh'` matched `'abcde'`.
- **`tsql_length(x)`** is DATALENGTH: bytes of text and binary, the storage size of a fixed-size type. `length` stays
  DuckDB's and counts characters, as LEN does (LEN also skips trailing spaces).

## `TSQL_VARCHAR(n)` and `TSQL_NVARCHAR(n)` (the owner, 2026-12-25)

A length matters to a linked server: SQL Server took 1.51 s for 500000 short rows of `varchar(max)` and 0.36 s for the same
rows as `varchar(40)` (2026-12-25; FreeTDS 0.37 s and 0.33 s). As `TSQL_VARCHAR(8000)` they took 0.37 s.

The two types state a length that is exact, and are sent as exactly that:

- **`TSQL_VARCHAR(n)`**, n from 1 to 8000 or `'max'`: n bytes of UTF-8. A client without UTF-8 gets `nvarchar(n)`.
- **`TSQL_NVARCHAR(n)`**, n from 1 to 4000 or `'max'`: n UTF-16 units of 2 bytes, always `nvarchar`.
- Casts cut by whole characters. An int that does not fit `nvarchar(n)` is an error, as in SQL
  Server, and not `*`.
- The common type is the longer one, `TSQL_NVARCHAR` if either is; over 4000 units, `max`. With a VARCHAR it
  is VARCHAR.
- A second modifier `'not null'` says how the column is described (spec 006).

## The columns of an attached SQL Server (the owner, 2026-12-27)

mssql-extension gives them the types `MSSQL_VARCHAR(n)` and `MSSQL_NVARCHAR(n)`. tsql does not register these names: until
2026-12-27 it registered `MSSQL_VARCHAR`, and then mssql-extension did not load after it. It knows the types by their name, so
the order of loading does not matter, and a DuckDB file with such columns is read without mssql-extension too.

- **Only the length counts.** In DuckDB the text is UTF-8, whatever collation the type states, and the door sends UTF-8. n bytes
  of a code page or n UTF-16 units are at most 3n bytes of UTF-8, so both types are sent and told as `varchar(3n)`: ten Cyrillic
  letters of a `varchar(10)` are 20 bytes. Over 8000, from n = 2667, it is `varchar(max)`.
- A cast from them to a `TSQL_` type cuts as from any text. A cast to them is not ours: it cuts nothing, so SQL Server itself
  refuses an INSERT of a text that is too long (error 2628). A value longer than 3n bytes, which only a written cast gives, is an
  error of the door and never sent.
- The common type of two with the same name and collation is the longer one; with anything else it is VARCHAR. Without the rule
  DuckDB takes the first of the two.

## In T-SQL

- **CAST, TRY_CAST, CONVERT, TRY_CONVERT** to `varchar(n)` give `TSQL_VARCHAR(n)`, to `nvarchar(n)` `TSQL_NVARCHAR(n)`, and to
  `sysname` `TSQL_NVARCHAR(128)`. Without a length n is 30, as in SQL Server. `varchar(max)` and `text` give
  `TSQL_VARCHAR('max')`, `nvarchar(max)` and `ntext` `TSQL_NVARCHAR('max')`. `char(n)`, `nchar(n)`, `varbinary(n)` and
  `binary(n)` have types of their own (spec 007).
- To these types `bit` is `1` and `0`, not DuckDB's `true` and `false`. A value of any type that does not fit is cut or an
  error, never sent longer than its column says.
- **A parameter** declared `varchar(n)` or `nvarchar(n)` is `TSQL_NVARCHAR(n)`, and its value is cut to that, as SQL Server cuts
  it. Without a length n is 1. A client counts the n of `varchar(n)` in bytes of its own code page and the value comes to
  DuckDB as UTF-8: n bytes would cut six Cyrillic letters of a `varchar(6)` to three. Over 4000 it is a plain VARCHAR. A number
  that does not fit is error 8114; SQL Server gives `*` for an int and `varchar(n)`.
- **The style of CONVERT** is applied by a function under the cast: `CONVERT(varchar(8), d, 112)` is
  `CAST(tsql_format(d, 112) AS TSQL_VARCHAR(8))`. It formats dates, times and bytes and leaves other types alone. On the way
  to a date `tsql_date_text(x, style)` reads the text in the order of the style, and `tsql_bytes(x, style)` hexadecimal digits.
  A date in another order than the style's is an error and never a date with day and month exchanged. Under TRY_CONVERT it is
  NULL.
- **A text cast to a date or a time without a style**, by CAST too, is read as with style 0: `'20240229'`, `'Feb 29 2024'`,
  `'01/02/2024'` with the month first, `'2024'`. A text without a date is of 1900-01-01, an empty one is that day at midnight, and
  `24:00` is no time. A literal is read while the query is parsed, and the cast gets it in ISO form: a function there would keep
  DuckDB from offering the query to an attached database (spec 007). Of anything else only TRY_CAST and TRY_CONVERT get the
  function, since DuckDB's cast would give NULL without a word. CAST of a column with such texts is an error, and
  `CONVERT(date, x, 112)` reads it. A text that is `yyyy-mm-dd` or `yyyy-mm-dd hh:mm:ss` is passed on as it is: 5 million of them
  take 0.17 s of CPU time against 0.09 s of DuckDB's cast (M4 Max).
- **`a + b`** joins texts and adds numbers. The dialect does not know the types, so it writes `tsql_add(a, b)`, which becomes
  `||` or `+` when it is bound, and then costs nothing. A text beside a number is cast to the number's type, as in SQL Server. The
  length of two stated lengths is their sum; over the longest n it is `max`, where SQL Server cuts the text. Two numbers written
  in the text stay `+`. A parameter without a type has the type of the other side.
- A view or a default that uses these functions needs the extension to be read, as one with `TSQL_VARCHAR(n)` does.
- **A column of a table** stays VARCHAR: SQL Server refuses a longer text there, and a cast would cut it.

## Not covered

- An INSERT into a column of a `TSQL_` type cuts silently; SQL Server fails with error 2628. The cast cannot tell
  the two apart.
- A `bit` inside `sql_variant` becomes `true` or `false`.
- Styles of CONVERT for float and money are read and not applied, 130 and 131 (Hijri) are an error.
- `datetime` is DuckDB's TIMESTAMP: its text has six digits of the second, not three, and `.` before them where SQL Server has
  `:` for `datetime`. A `varchar(23)` cuts style 121 to the same text.
- `'Feb 2024'` is no date here and the first of February in SQL Server. `'2024-02-29T10:20'`, without seconds, is one here. A
  text with an offset has a `datetime` here and none in SQL Server.
- `CONVERT(varchar(3), 0x0102, 1)` gives `0x0`: SQL Server drops a half byte.
- DuckDB's own expressions lose the length (`a || b`, `upper(a)`, literals). T-SQL's literals, CASE, `+`, UPPER and the like
  keep it (spec 007); a function that is not listed there does not.
- `tsql_length` of decimal, time, datetime2 and datetimeoffset.
- mssql-extension registers the type too. Loaded first, it keeps its own cast from VARCHAR, which does not cut; loaded
  second, it fails to load ("already exists"). Both need a follow-up there: register if absent, cut, the common type.

## Tests

`test/sql/tsql_varchar.test`, `test/sql/tsql_text.test`, `test/sql/tsql_cast.test`, `test/sql/tsql_convert.test`. By hand 2394 expressions, 41 styles among them, were compared with SQL
Server 2025 (2026-12-25): one differs, the half byte above.
