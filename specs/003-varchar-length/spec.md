# 003 - varchar(n): the length of text

Status: implemented (the T-SQL translation to it is not)

## Problem

DuckDB drops n of `VARCHAR(n)`: a result column says only VARCHAR, so the door has to send `varchar(max)`, and
`CAST(x AS varchar(3))` does not cut.

## Design

- **`MSSQL_VARCHAR(n)`** carries n (1 to 8000, bytes of UTF-8) in the type; `'MAX'` states no length. The name and the
  form are mssql-extension's, so the two read each other's types. The dialect will write it for `VARCHAR(n)`.
- **Casts** do what SQL Server 2025 does (measured 2026-12-24): text, dates and times are cut, by whole characters;
  tinyint, smallint and int become `*`; the other types fail (TRY_CAST gives NULL).
- **Common type** (UNION, CASE, COALESCE, comparisons): the longer length; with a plain VARCHAR, VARCHAR. Without the
  rule DuckDB takes one of the two types and the cast loses text: `a = 'abcdefgh'` matched `'abcde'`.
- **`tsql_length(x)`** is DATALENGTH: bytes of text and binary, the storage size of a fixed-size type. `length` stays
  DuckDB's and counts characters, as LEN does (LEN also skips trailing spaces).

## `TSQL_VARCHAR(n)` and `TSQL_NVARCHAR(n)` (the owner, 2026-12-25)

An `MSSQL_VARCHAR(n)` may come from an attached SQL Server, with a column of another code page, and the text of its type
does not say which. So the door leaves room for it: a linked server is told `nvarchar(n)`, and over 4000 it is `varchar(max)`
(spec 006). `max` is slow to read: SQL Server took 1.51 s for 500000 short rows of `varchar(max)` and 0.36 s for the same rows
as `varchar(40)` (2026-12-25; FreeTDS 0.37 s and 0.33 s). As `TSQL_VARCHAR(8000)` they took 0.37 s.

The two types of our own state a length that is exact, and are sent as exactly that:

- **`TSQL_VARCHAR(n)`**, n from 1 to 8000 or `'max'`: n bytes of UTF-8. A client without UTF-8 gets `nvarchar(n)`.
- **`TSQL_NVARCHAR(n)`**, n from 1 to 4000 or `'max'`: n UTF-16 units of 2 bytes, always `nvarchar`.
- Casts cut as those of `MSSQL_VARCHAR(n)`, by whole characters. An int that does not fit `nvarchar(n)` is an error, as in SQL
  Server, and not `*`.
- The common type is the longer one, `TSQL_NVARCHAR` if either is; over 4000 units, `max`. With a VARCHAR or an
  `MSSQL_VARCHAR(n)` it is VARCHAR.
- A second modifier `'not null'` says how the column is described (spec 006).

## Not covered

- An INSERT into `MSSQL_VARCHAR(n)` or a `TSQL_` type cuts silently; SQL Server fails with error 2628. The cast cannot tell
  the two apart.
- Expressions lose the length (`a || b`, `upper(a)`, literals); SQL Server computes it.
- `tsql_length` of decimal, time, datetime2 and datetimeoffset.
- mssql-extension registers the type too. Loaded first, it keeps its own cast from VARCHAR, which does not cut; loaded
  second, it fails to load ("already exists"). Both need a follow-up there: register if absent, cut, the common type.

## Tests

`test/sql/tsql_varchar.test`, `test/sql/tsql_text.test`.
