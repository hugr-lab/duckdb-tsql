# Spec 007: the queries a linked server pushes

- **Status**: implemented
- **Date**: 2026-12-25
- **Author**: hugr lab

## Summary

With the metadata of spec 006, SQL Server sends joins, filters and aggregates over DuckDB's tables as one text. This spec closes
what is still missing for those texts: a few functions and forms, the types of sums and averages, the order of
`uniqueidentifier`, and the types of text expressions. The measure is a corpus of queries whose answers SQL Server gave itself.

## Problem

Two corpora were run through a linked server of SQL Server 2025 (MSOLEDBSQL19) to the door, and over the same rows in SQL Server's
own tables (2026-12-25, at `fd70e39`): 329 queries, each function, join and aggregate it can push; and 56 with literals, CASE,
casts and arithmetic in the select list.

**A wrong answer without an error**

| What | Now | SQL Server |
| --- | --- | --- |
| `a ^ b` | a power | XOR |
| `LIKE 'C[1-3]%'` | brackets are text: no rows | a class of characters |
| `AVG(ti)`, a `tinyint`, 99.5 | 100: the provider rounds our fraction | 99 |
| `MIN`, `MAX`, `ORDER BY` of `uniqueidentifier` | DuckDB's order | its own order |
| a merge join on `uniqueidentifier` | 13 rows of 20000: SQL Server trusts the order it asked for | 20000 |
| `CONVERT(nvarchar(max), name) + N'x'`, `MAX` of `nvarchar(max)` | UTF-8 read as UTF-16: `潲⁷砵` | `row 5x` |

**An error**: `COUNT_BIG`, `STDEV`, `STDEVP`, `VAR`, `VARP`, `CHECKSUM_AGG`, `SOUNDEX`, `{guid'...'}`, `WITH (NOLOCK)`,
`CAST(id AS varbinary(8))`, and **a plain text literal in the select list**: `SELECT 'q', id FROM srv.db.main.t`, `CASE WHEN ... THEN
'many' END` and `UPPER(CAST(name AS varchar(20)))` are error 7346.

**Another type**, which only a client that connects itself sees: `SUM(int)` is decimal and not `int`, `COUNT(*)` `bigint` and not `int`,
`AVG(decimal)` and a division of decimals `float` and not decimal.

## Design

The layers stay those of spec 001: the grammar, a rewrite of the tree where the types do not matter, a `tsql_*` function where they do. Such
a function is replaced when it is bound wherever DuckDB has the operation, as `tsql_add` is, so filters and the optimizer see plain
operators.

### The type of a text

The provider converts a short text of any kind to the type SQL Server expects, but passes a `max` text through as it is. Measured,
with `reverse` replaced by a macro of a chosen type:

| Sent by the door | expected `varchar(n)` | `nvarchar(n)` | `varchar(max)` | `nvarchar(max)` |
| --- | --- | --- | --- | --- |
| `varchar(n)` or `nvarchar(n)` | right | right | error 7341 | error 7341 |
| `varchar(max)` | error 7346 | right | right | error 7347 or garbage |
| `nvarchar(max)` | right | error 7346 | garbage | right |

So two facts must survive an expression: whether it is `max`, and for `max` whether it is Unicode. A plain VARCHAR stays
`varchar(max)`, as the metadata tells it.

- **`nvarchar(max)` and `ntext`** become `TSQL_NVARCHAR('max')`, not `TSQL_VARCHAR('max')`.
- **A literal in a select list** states its length: `'q'` is `TSQL_VARCHAR(1)`, `N'q'` `TSQL_NVARCHAR(1)`, `0x01` `TSQL_VARBINARY(1)`.
  Anywhere else it stays a literal, which DuckDB compares and pushes down best. It also stays one in `CREATE TABLE AS`, whose
  column would cut later rows, and in a statement with a recursive CTE, whose first part gives the type of all rows.
- **CASE, IIF, COALESCE, ISNULL, UPPER, LOWER, LTRIM, RTRIM, TRIM and REVERSE** are wrapped in `tsql_text(x)`. When it is bound it
  looks at what x is made of (columns, casts, literals) and becomes x cast to that type, or x itself where VARCHAR says enough: the
  longest of the branches, Unicode if any of them is, `max` if any of them is. `+` counts the same way and adds the lengths.
  `SPACE` is `TSQL_VARCHAR(8000)`.
- **`N'x'` does not make an expression Unicode.** From a database whose collation is not UTF-8, SQL Server pushes the `'x'` of
  `name + 'x'` as `N'x'` and still expects a `varchar(max)`; where it expects `nvarchar(max)` it writes `CONVERT(nvarchar(max), ...)`.
- **The common type** of a plain VARCHAR and any of these stays VARCHAR: a parameter is a `TSQL_NVARCHAR(n)`, and a comparison
  with one must not cast the column, or the filter is not pushed down.
- **`varbinary(n)` and `binary(n)`** in a cast get types of their own, `TSQL_VARBINARY(n)` and `TSQL_BINARY(n)`, the second filled
  with zeros. `CAST(id AS varbinary(8))` gives the bytes of the number, high byte first; a number keeps its low bytes and a text
  its first; the bytes of an `nvarchar` are UTF-16, of a `uniqueidentifier` SQL Server's order. A column stays BLOB.
- **`TSQL_CHAR(n)` and `TSQL_NCHAR(n)`** (the owner, 2026-12-25): what a written `CAST` or `CONVERT` to `char(n)` and `nchar(n)`
  gives. The text is cut to n and padded with blanks to n (bytes of UTF-8, UTF-16 units), and is sent as `char(n)` and `nchar(n)`.
  Without the blanks `nchar(10)` is error 7347 at the linked server. Nothing else has these types: texts, columns and results
  stay `varchar` in UTF-8, and in an expression with another text they are one.
  No table of DuckDB declares a `char` or `nchar` column: `CREATE TABLE t (c char(10))` makes a VARCHAR, and the metadata of
  spec 006 never names these types. A view or a `CREATE TABLE AS` over such a cast is told as `varchar(n)` or `nvarchar(n)`.

### Aggregates

| T-SQL | Becomes |
| --- | --- |
| `COUNT(x)`, `COUNT(*)` | the same with an `int`; more than 2147483647 is error 8115 |
| `COUNT_BIG` | `count` |
| `STDEV`, `STDEVP`, `VAR`, `VARP` | `stddev_samp`, `stddev_pop`, `var_samp`, `var_pop` |
| `SUM` | `int` for `tinyint`, `smallint` and `int`, `bigint` for `bigint`; over it error 8115 |
| | `decimal(38, s)` for `decimal(p, s)`, `float` for `real` and `float` |
| `AVG` | the type `SUM` has; whole numbers are cut towards zero |
| | `decimal(38, max(s, 6))` for `decimal(p, s)` |
| `CHECKSUM_AGG` | the XOR of the values, NULLs left out |
| `MIN`, `MAX`, `GROUP BY`, windows | DuckDB's own |

All of them are DuckDB's own aggregates with a function around the result: `SUM(x)` is `tsql_sum(sum(x), min(x))`, `AVG(x)`
`tsql_avg(sum(x), count(x), min(x))`, `COUNT(x)` `tsql_count(count(x))`. The `min` is there for its type only, since a sum of any whole
number is a HUGEINT; nothing reads it once the function is bound, and the optimizer drops it. So the optimizer still sees `sum` and
`count`. The other types keep DuckDB's: `SUM` of HUGEINT is what it was. DISTINCT and a window work as before.

The argument is written two or three times, so `SUM` or `AVG` in the argument of another one, in a subquery too, is refused as SQL
Server does (error 130): the text would double with every level. Only the `SUM` of a window may be over one of a group.

The formula of `CHECKSUM_AGG` was compared with SQL Server's on 540 values of both signs.

### The types stand outside of the query

DuckDB offers a query over an attached database (SQL Server, PostgreSQL and others) to that database as it is parsed. One `tsql_*`
function in it, and the whole query is refused: SQL Server was asked for 20000 rows instead of 50 groups. A subquery is offered on its
own. So a SELECT is divided (the owner, 2026-12-25):

    SELECT k, SUM(i) AS s, UPPER(t) AS u FROM t WHERE .. GROUP BY k, t

    SELECT tsql_1 AS k, tsql_sum(tsql_2, tsql_3) AS s, tsql_text(upper(tsql_4)) AS u
    FROM (SELECT k AS tsql_1, sum(i) AS tsql_2, min(i) AS tsql_3, t AS tsql_4 FROM t WHERE .. GROUP BY k, t)

- Joins, conditions, groups, aggregates and windows are inside, in DuckDB's words; what gives a type is outside. An expression that needs
  nothing of ours, or that we do not know, goes inside as a whole.
- `ORDER BY` with TOP is inside, with TOP, by DuckDB's rules: a `uniqueidentifier` in its order, an average before it is cut. The place of
  NULL stays SQL Server's; it is a part of `ORDER BY` and no function.
- `ORDER BY` without TOP is outside, as all rows come anyway. There a `uniqueidentifier` has SQL Server's order.
- A key that `ORDER BY` has already, by whatever name or number, is dropped: it orders nothing. SQL Server refuses it (169).
- In a condition `tsql_text`, `tsql_sum` and `tsql_count` are left out: only their type differs, and it is not seen.
- Not divided: a select list with `*`, `DISTINCT`, a subquery of an expression, the parts of a recursive CTE, a TOP ordered by an alias
  with `NEWID()` inside. Their answers are the same, but the query is not offered as a whole where a type of ours is in it. Neither is
  one that has ours inside: `GROUP BY UPPER(t)`, a cast to `varchar(n)`, a division, `^` or a `LIKE` with a set in a condition.

### `TOP n PERCENT` rounds up

SQL Server takes `ceil(n * rows / 100)` rows, DuckDB's `LIMIT n%` rounds down: of three rows `TOP 10 PERCENT` was none instead of one
(found on 2026-12-26). DuckDB has no setting for it, so the rows are numbered and counted:

    SELECT TOP 10 PERCENT a FROM t ORDER BY b

    SELECT a FROM t QUALIFY row_number() OVER (ORDER BY b) <= tsql_top_percent(count(*) OVER (), 10) ORDER BY b

- The arithmetic is SQL Server's, in this order and in `float`: it gave the same number of rows in 150 cases chosen so that five other
  ways to compute it differ. A percent outside of 0 to 100 and NULL are errors, as there.
- With `DISTINCT`, and ordered by a window or by a value that must be made once (`NEWID()`, a subquery), the query goes into a subquery and
  this around it. With `*` over a join, two columns of one name are then `id` and `id_1`. With `*`, a position in `ORDER BY` is an error.
- It works in a correlated subquery too, where DuckDB has no `LIMIT n%`. It costs a sort more: 0.8 s instead of 0.5 s for a tenth of ten
  million rows.

Who needs a certain query to run at the source writes it in DuckDB's SQL: `QUACK` (spec 005).

### Operators, functions and forms

- **`a ^ b`** is DuckDB's `xor`, of two `bit` too: `tsql_xor(a, b)` until the types are known. `^`, `&` and `|` stand beside `+` and `-`
  and are read from left to right, `~` before everything, as T-SQL has it: `a ^ b * c` is `a ^ (b * c)`. Operators written together are
  T-SQL's: `~-1`, `5^-1`.
- **`a / b`** of decimals is a decimal, by SQL Server's rule: precision `p1 - s1 + s2 + max(6, s1 + p2 + 1)`, scale `max(6, s1 + p2 + 1)`,
  brought under 38 by giving up scale down to 6; the rest is cut. By zero it is error 8134. A whole number beside a decimal is a decimal
  as wide as its type, one written in the query as wide as its digits. Only the types tell, so it is `tsql_divide(a, b)`, which DuckDB's
  own division replaces when it is bound; `7 / 2` is DuckDB's from the start.
- **`LIKE`** stays DuckDB's while its pattern is a literal without `[`. Otherwise it is `tsql_like(x, pattern [, escape])`, with `[abc]`,
  `[a-z]`, `[^a]`, by code points. An unclosed `[` and an empty `[]` match nothing, as in SQL Server. A cancel ends it within a value too.
- **`CHARINDEX`** with a start and **`STUFF`** are DuckDB's `instr` and `substr` while the texts are columns, constants or parameters
  and the numbers are written as such; otherwise `tsql_charindex` and `tsql_stuff`, so that nested calls do not repeat their arguments.
- **`SOUNDEX`**: four signs, `0000` for a text that does not begin with a Latin letter; it stops at the first sign that is not one.
- **`{guid'...'}`, `{d'...'}`, `{t'...'}`, `{ts'...'}`** are a `uniqueidentifier` and three `datetime`, `{t'...'}` on today's date. `{fn ...}` is
  the function inside. All of it is read by the grammar.
- **Table hints**, `WITH (...)`: those about locks (`NOLOCK`, `READUNCOMMITTED`, `HOLDLOCK` and the like) and `INDEX(...)`, `FORCESEEK`,
  `FORCESCAN` are read and dropped, `WITH` may be left out. An unknown one is an error. They are read in FROM; those of the table an
  UPDATE, INSERT or DELETE writes to come with DML.

### The order of `uniqueidentifier`

SQL Server compares the bytes of its storage from the last group: 10-15, 8-9, 7-6, 5-4, 3-0 of the text's sixteen. This
formula sorted 20000 values, and one for each group, exactly as SQL Server did. The decision to repeat only the place of NULL (2026-12-24)
stands for ties and collations; here the difference loses rows.

So `ORDER BY x` without TOP, which is how SQL Server asks for the rows of a merge join, becomes `ORDER BY tsql_order(x)`: a value with
those bytes in that order, which DuckDB sorts as it is, and `x` itself for every other type once bound. Only what may be a
`uniqueidentifier` is wrapped: a column, MIN, MAX, CASE, COALESCE, a cast to it. Everything else keeps DuckDB's order (the owner,
2026-12-25): TOP, MIN, MAX and windows, since `tsql_order` there would keep the query from the source.

### Metadata templates

The templates of spec 006 call `lower` and `upper` by a bare name, so a macro of that name in the user's database breaks every four-part
name (found by this measurement). Their functions are looked up in `system.main` from now on.

### Steps

1. The type of a text; the templates' functions.
2. Aggregates; the order of `uniqueidentifier`.
3. `^`, division, LIKE, SOUNDEX, the escapes and the hints.

Each step is a pull request and turns its part of the corpora green.

## Enforcement & security

Nothing new is let in: the texts are read by the grammar as before, and a platform sees the same statements. Under acl the new
`tsql_*` functions must be in its list of allowed ones, or a pushed query is refused; this is a note for that repository. An
unknown hint or escape is an error, never dropped in silence.

## Testing

- The corpora are `test/clients/pushdown_queries.sql`, 380 queries. By hand, `linked_pushdown.py` asks them through a linked server and of
  SQL Server's own tables with the same rows, and compares the answers. CI has no SQL Server: there `pushdown.py` asks the door the 314
  texts SQL Server pushed for them (`pushdown.sql`, taken from its plans), and `run.sh` compares the answers with SQL Server's.
- sqllogictests for each rule: transpiled texts, types by `typeof`, a view over a cast to `nchar(n)`, overflow, NULL, empty groups, DISTINCT, windows, more rows than a vector.
- What reaches SQL Server from a query over an attached database is looked at by hand, with mssql-extension's log.
- The merge join on `uniqueidentifier` and on a text is part of `linked_server.py`.
- Speed: `SUM`, `AVG` and `COUNT` within 10% of DuckDB's over 100 million rows, a `LIKE` without `[` with the same plan as DuckDB's. Measured at
  the step; if a `tsql_*` aggregate is slower, the spec is brought back to the owner.
  Step 2 on an M4 Max, the divided queries: grouped, over a join, in a window and sorted, the medians of 7 runs are 0.91 to 1.11 of
  DuckDB's time and the best runs 0.95 to 1.06; whole aggregates take 5-7 ms in both, within the 1 ms of the timer.
  Step 3 over 10 million rows: a division of `decimal(9, 2)` takes 8 ms, as one of `float`; one that does not fit in 64 bits 0.24 s.
  `LIKE '[1-3]__row'` takes 15 ms, the same as a regular expression 21 ms.

## Known differences

- `<`, `>`, BETWEEN, `MIN`, `MAX`, a window's `ORDER BY` and `TOP n ... ORDER BY` on `uniqueidentifier` use DuckDB's order: TOP may take other
  rows than SQL Server. ORDER BY over a UNION does too.
- `TOP n ... ORDER BY AVG(int)` orders by the average before it is cut, so rows whose cut averages are equal may come in another order.
- `HAVING SUM(int) > n` compares a sum over an `int` where SQL Server fails with error 8115.
- `name + N'x'` with a plain VARCHAR is `varchar(max)`, not `nvarchar(max)`. A text of a function that is not listed above is
  `varchar(max)` too.
- A UNION of `varchar(max)` and `nvarchar(max)` is VARCHAR.
- A text over the longest n is `max` and is not cut, where SQL Server cuts it.
- A date, a decimal, a `float` or an unsigned integer wider than a byte has no cast to `varbinary(n)`.
- `AVG(int)` gives the average where the sum is over an `int`; SQL Server fails with error 8115. `SUM(bit)` and `CHECKSUM_AGG` of a
  `bigint` in the range of `int` give a number where SQL Server refuses the type.
- `money` is `decimal(19, 4)`: `mo / 3` has six digits after the point, not four.
- `LIKE` compares by code points: an emoji is one sign, two for `nvarchar` in SQL Server's collations without `_SC`. `'-' LIKE N'[a-]'`
  is true, as with a `varchar` pattern there.
- `APPROX_COUNT_DISTINCT` is another estimate. Rows that tie in a `TOP` come in our order.
- `AVG` and `/` of a HUGEINT or an unsigned type have no counterpart and keep DuckDB's types; beside a decimal they are as wide as their type.
- A blank at the end of a text counts in LIKE and `=`, as everywhere in the door, the blanks of a `TSQL_CHAR(n)` too.

## Alternatives considered

- **Every text as `nvarchar(max)`**: right for `varchar(n)` and `nvarchar(max)`, an error for `nvarchar(n)`, garbage for `varchar(max)`.
- **Every text as `varchar(8000)`**: cannot carry a longer one, and is an error where `max` is expected.
- **Deriving the type in the door from the plan**: a subquery has lost it by then.
- **Telling columns of `uniqueidentifier` as another type**: SQL Server would not join them with its own.
- **ROUND, DATEADD, SUBSTRING and the rest**: SQL Server computes them itself over four-part names. They matter to OPENQUERY and to clients
  that connect themselves, and are the next spec.

## Follow-ups

The functions by the catalog, `sys.*` views, then DML.
