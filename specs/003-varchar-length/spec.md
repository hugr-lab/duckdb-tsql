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

## Not covered

- An INSERT into `MSSQL_VARCHAR(n)` cuts silently; SQL Server fails with error 2628. The cast cannot tell the two apart.
- Expressions lose the length (`a || b`, `upper(a)`, literals); SQL Server computes it.
- `tsql_length` of decimal, time, datetime2 and datetimeoffset.
- mssql-extension registers the type too. Loaded first, it keeps its own cast from VARCHAR, which does not cut; loaded
  second, it fails to load ("already exists"). Both need a follow-up there: register if absent, cut, the common type.

## Tests

`test/sql/tsql_varchar.test`.
