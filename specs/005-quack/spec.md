# Spec 005: QUACK - DuckDB's own SQL through the door

- **Status**: implemented
- **Date**: 2026-12-25
- **Author**: hugr-lab

## Summary

A text that begins with the word `QUACK` is DuckDB's SQL, not T-SQL: `EXEC ('QUACK FROM t SELECT ...') AT srv`. The rest of
the text is read by DuckDB's own grammar instead of the dialect. Everything around it stays: the door, the session, the
parameters, the rights.

## Problem

A client of the door writes T-SQL only. What the dialect cannot say, it cannot reach:

- DuckDB's own syntax and functions: `FROM t SELECT ...`, `GROUP BY ALL`, `list[2]`, `* EXCLUDE (x)`.
- Meanings the dialect changes or will change: `7 ^ 2`, `/` on integers, the order of NULL.
- A bulk load. A linked server inserts row by row, one round trip each (2000 rows took 2000 of them). DuckDB can fetch the
  rows itself: `INSERT INTO t FROM mssql_scan(...)`.

## Design

### The prefix

```sql
EXEC ('QUACK FROM range(5) SELECT sum(range)::INT AS s') AT srv;
EXEC ('QUACK INSERT INTO push.main.t FROM mssql_scan(''ms'', ''SELECT ...'')') AT srv;
EXEC ('QUACK SELECT ?::INT + 1 AS a', 41) AT srv;
SELECT * FROM OPENQUERY(srv, 'QUACK SELECT ti, count(*) AS c FROM push.main.t1 GROUP BY ALL');
```

- `QUACK` in any case is the first word of the text, after spaces and comments, and a space or a comment follows it.
  Anywhere else it is a name like any other: `SELECT 1 AS quack`.
- It holds to the end of the text. The text may have several statements, divided by `;`. T-SQL and DuckDB's SQL are not mixed
  in one text.
- It is part of what the dialect reads, so it works wherever a T-SQL text does: a batch, `sp_executesql`, `sp_prepare`, the
  describe procedures, `TSQL <literal>` outside a door, `tsql_transpile`.
- **The door does not change its way**: it sends `TSQL <literal>` as before and never looks for the word.

### How it is read

- The dialect finds the word before its tokenizer rewrites anything, and gives the rest to DuckDB's parser. The dialect's
  rewrites of the tree do not run either.
- **DuckDB's built-in grammar, without those of extensions.** So `TSQL` and what other extensions add is a syntax error in it, as
  it is in a T-SQL text. The connection's settings that a parser takes (`integer_division`, `preserve_identifier_case`,
  `max_expression_depth`, `regex_match_operator_semantics`) hold; on a door `max_expression_depth` is at most DuckDB's default.
- A chain of tables, joins or set operations, and queries inside of one another, count in `max_expression_depth`, here and in
  T-SQL. DuckDB notices one only as it binds, and copies and destroys its tree by recursion: some hundred thousand links take the
  process. `UNION`s of one kind stand side by side and are no chain. The text of `query('...')` DuckDB reads itself, with the
  grammar of the connection: the extension that brings `TSQL` to every connection counts there too. A client of a door that
  takes this grammar away from its connection gets an error for the statements that follow in the text.
- An error's position is that in the whole text, the word included.

### Parameters

A linked server turns `?` into `@P1` and declares `@P1 int`. In DuckDB `@` is the absolute value, and `@P1 + 1` would be
`@(P1 + 1)`. So outside strings, quoted names and comments, `@` directly before a letter or `_` begins a variable, as in
T-SQL, and is read as `$P1`. The text keeps its length. The absolute value of a column is `abs(x)` or `@ x`; `a <@ b` needs
its spaces. `$name` works too. `@@SPID` and the like are T-SQL and are not known here.

The values are bound as today: the declared type wins (spec 004). They reach queries, DML, `CALL`, `CREATE TABLE ... AS`,
views, `COPY` and `EXPLAIN`; in other statements (`SET VARIABLE`, `CREATE TYPE ... AS ENUM (SELECT ...)`) a variable is an
error, and `PIVOT` takes one only with its values listed (`ON k IN (...)`), as in DuckDB.

### Transactions

`BEGIN`, `COMMIT` and `ROLLBACK` after `QUACK` are refused: "transactions are begun and ended in T-SQL, not after QUACK". The
door keeps count of them and tells the client, and a text that ends a transaction must be recognised while another request
has the turn. Both read the dialect's statements. `ATOMIC QUACK ...` makes one transaction of the text
(spec 017). A `QUACK` text runs inside a transaction that T-SQL or the client's library began.

`USE` and `SET` work and end where they end today: with the call, or at a reset.

### Differences to know

- DuckDB's rules hold: `^` is power, `/` on integers divides exactly, NULL sorts last, names of columns are DuckDB's.
- The answer goes to the client like any other, so a type the door cannot send is converted as today (a list is text).
- DuckDB writes to one attached database per transaction.

## Enforcement & security

- `QUACK` gives no new rights. The dialect is DuckDB's grammar with changes, so a client could already write most of this. The
  tree goes where the dialect's goes, and a platform decides on it in the same place.
- `ACL ...` after `QUACK` is a syntax error, because the grammar is the built-in one. With the connection's own grammar a
  client could put a platform's statements inside, where the platform does not expect them.
- Without a platform a login may do what the instance may, as today.

## Testing

- sqllogictest through `TSQL <literal>`: the word's place and case, comments before it, a column called `quack`, several
  statements, error positions, variables beside strings, names, comments and `$tag$`, `TSQL` inside, a transaction refused.
- The door's C++ test: a batch, a call with parameters, `sp_prepare` and its description, `USE` in a call, a `QUACK` text
  beside a running request, and the test's platform, which must see each statement.
- SQL Server's linked server by hand: `EXEC ... AT` with parameters, OPENQUERY alone and joined with a local table.

**Checked by hand** from SQL Server 2025 through a linked server: `EXEC ... AT` with and without parameters, OPENQUERY alone
and in a join, three statements in one text, `INSERT ... FROM mssql_scan`, `COPY` with a parameter, the place of an error.

**Not checked yet**: acl. The test's own platform sees and refuses `QUACK` texts.

## Alternatives considered

- **`QUACK '<literal>'` as a statement of the dialect**: a plain rule, and it mixes with T-SQL, but inside `EXEC ('...')` its
  quotes are doubled twice.
- **A session option** (`SET ... = 'duckdb'`): connections of a linked server are pooled and reset, and OPENQUERY has one text.
- **The door looks at the first word**: the door never reads a client's text.
- **The connection's grammar**: see security.
- **Transactions of DuckDB turned into the door's**: possible later; T-SQL has them already.

## Follow-ups

- Bulk load recipe for `docs/`: `mssql_scan` from a linked server, and the lock a transaction can put in its own way when
  SQL Server reads itself through DuckDB.
