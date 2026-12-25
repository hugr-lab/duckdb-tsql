# Spec 004: the TSQL statement - T-SQL is read by the PEG grammars only

- **Status**: accepted
- **Date**: 2026-12-25
- **Author**: hugr-lab

## Summary

T-SQL enters DuckDB as one statement of DuckDB's own grammar, `TSQL <literal> [(name := value, ...)]`. The rule reads the
literal with the T-SQL dialect and gives DuckDB the parsed tree. The door sends every client text this way and never looks
into it. `tsql_execute(text, parameters)` does the same for a SELECT inside another query. This replaces the marker `TSQL
<batch>` of spec 001 and the hand-written readers of the door.

## Problem

- `TSQL <batch>` is recognised by a `parser_override`, which runs only with `allow_parser_override_extension = 'fallback'`
  and outside DuckDB's grammar. acl reads statements through grammar extensions, so the two do not meet.
- The door was built first to prove the protocol, and some of its parts read SQL by hand: the declarations of
  `sp_executesql`, the start of a batch (is it a ROLLBACK?), procedure names.
- Two parsers of one language disagree sooner or later, and under acl a disagreement is a hole.

## Design

### The statement

```sql
TSQL $x$SELECT TOP 5 [it's] FROM orders$x$
TSQL $x$SELECT id FROM orders WHERE id = @id AND day = @day$x$ (id := 42, day := NULL::DATE)
SELECT * FROM tsql_execute('SELECT id FROM orders WHERE id = @id', {'id': 42});
```

- A `GrammarExtension` named `tsql` adds the rule to `Statement`: `TsqlStatement <- 'TSQL' StringLiteral
  Parens(List(TsqlArgument))?`, `TsqlArgument <- TypeFuncName ':=' Expression`. The literal is `'...'`, `N'...'` or
  `$tag$...$tag$`. It works with acl's grammar in either order.
- The extension adds `tsql` to `active_grammar_extensions` of each connection, those open at load included, and keeps what
  is there. `allow_parser_override_extension` is no longer needed.
- **Why a literal.** DuckDB gives a composed grammar its default tokenizer, which fails on `[it's]`, `[a;b]` and `#t`.
  Inside the literal the dialect's own tokenizer reads. DuckDB's hook for quoted names (`IsQuotedIdentifierDelimiter`)
  cannot replace it: it closes a name with the character that opened it.
- **The result.** One statement is returned as it is. Several become one `MultiStatement`, in order; the caller runs its
  parts. As a plain query DuckDB refuses it when a part before the last returns rows or a part is a transaction's.
- `TSQL <batch>` without a literal is gone. `SET current_dialect = 'tsql'` stays for reading T-SQL by hand.
- An error's position is that in the whole query, also for errors found after parsing; the door gives it within the client's
  text. In `'...'` each `''` moves the places after it by one; `$tag$` is exact.

### Parameters

- `@a` becomes DuckDB's named parameter `a`. With no list the values come through the API (`Prepare`, `Submit`), typed.
- With a list, each expression replaces its variable. A variable that is not in the list is error 137; a name given twice is
  error 134.
- `PREPARE q AS TSQL ...` and `CREATE TABLE t AS TSQL ...` work. `EXPLAIN TSQL ...` needs a choice of its own in DuckDB's
  grammar, which step 1 adds.

### tsql_execute

- A table function that replaces itself with the parsed query, as DuckDB's `query()`. So: a constant text, exactly one
  SELECT. For anything else there is the statement.
- Parameters are a STRUCT, as in mssql-extension's `mssql_scan_params`.
- Who may call it is the platform's decision. acl decides a statement before the function opens, so **a grant on it is a
  grant on any SELECT the instance can run**, as with `query()`.

### The door

It never divides, searches or rewrites a client's text.

| Request | What the door does |
| --- | --- |
| a batch | `TSQL <literal>`; runs its parts in order |
| `sp_executesql` | the same; the values are bound with their declared types |
| `sp_prepare`, `sp_prepexec` | prepares `TSQL <literal>`; describes the columns with a typed NULL in the tree for each variable |
| `sp_execute` | runs the plan with new values; no parsing |
| a procedure by name | `EXEC` reads the name alone; then `TSQL <literal>` of `EXEC [name] [@a] = @tsql_argument_0`; the types are those on the wire |
| `sp_describe_undeclared_parameters` | binds without values; DuckDB deduces the types |

- The literal's tag is one the text does not contain. A name from the wire is written inside the literal, never outside, and
  in brackets, so nothing in it is read as SQL. What `EXEC` does not read as one name is error 2812.
- **The declared type wins**: the door casts a value to it before binding. DuckDB then binds with the value's type, not with
  one it deduced, so `id = @p` with 1.5 finds nothing.
- The columns are described with typed NULLs because a plan made without values may promise others: `coalesce(@p, 1)` is
  INTEGER there and DECIMAL when it runs.
- What a statement is (a transaction's, `SET`, a call of the door's own procedures) follows from the tree.

What is read by hand today and what replaces it:

| Today | Instead |
| --- | --- |
| the declarations `@a int, @b nvarchar(50) = N'x' OUTPUT` | a dialect of its own, `tsql_declarations`: the list is its only statement, a type's name and size come as written |
| the first words of a batch, so that a ROLLBACK does not wait | when another request has the turn, the dialect reads the text without the connection and the first statement's kind decides |
| `EXEC <name>` cut at `;`, a name stripped of its quotes | the dialect's `EXEC` rule, which learns `;1` and `master..name` |
| a pass over the text for `SET QUOTED_IDENTIFIER` | the dialect's tokenizer; whether a batch starts with it on or off picks `tsql` or `tsql_quoted_identifier_off` |

A binary default (`@a varbinary(2) = 0x01`) is a syntax error; before, its digits were taken for text.

The checks behind the declarations stay as they are: the errors 131, 134, 1001, 1002, 2715, 2716 and 2717. A probe of the
rule agreed with today's reader on 43 of 49 types. `double precision` only the rule can read. The other five are the
dialect's gaps, also in `CAST`, and are closed here, with one found in step 1:

| Type | The dialect today | SQL Server |
| --- | --- | --- |
| `decimal` | DECIMAL(18,3) | `decimal(18,0)` |
| `binary(n)`, `varbinary(n)` | an error | allowed |
| `sys.int` | an error | `int` |
| `timestamp` | a date and time | `rowversion`, 8 bytes |
| `[float]`, `[bit]`, `[tinyint]`, `[nvarchar](max)`: names in brackets, as SSMS writes them | 4 bytes, a bit string, signed, an error | the same types as without brackets |

### Assignments

`SELECT @a = ...`, `SET @a = ...`, `DECLARE` and OUTPUT parameters stay errors. They come with a spec of their own: a
statement of the batch then names the variables its result goes to, and the door sends their last values.

## Enforcement & security

- A text the grammar cannot read does not run. There is no second reader to fall back to.
- acl sees the tree the rule returns. Checked on a connection bound with `acl_bind_role`: the role's rows only, a physical
  table refused, a write refused, `ACL ROLE ...` inside the literal is a syntax error, `active_grammar_extensions` cannot be
  set.
- **Under acl a batch of several statements is refused** until acl takes a list of queries (its draft spec 235, with
  duckdb-ext-common's draft 026). One statement per batch works.

## Testing

- sqllogictest: the statement, its list, `PREPARE`, `CREATE TABLE AS`, names like `[it's]` and `[a;b]`, a table called
  `tsql`, error positions; `tsql_execute` and what it refuses; every type in a declaration and in `CAST`.
- The door's C++ test: its present cases must pass unchanged, with a ROLLBACK beside a running request among them.
- With acl: the list above, as a test in acl's repository.
- The programs of `sp_*` calls against SQL Server 2025 and the door, line by line, as in spec 002.

**Measured** on a Mac (M4 Max, release build, one row, 3000 calls, best of 3), in microseconds per call:

| | `SELECT @id` | a filter on 1000 rows | a join with GROUP BY |
| --- | --- | --- | --- |
| a plan, as today (a cast in the tree) | 23 | 94 | 268 |
| a plan from `TSQL <literal>`, a typed value | 60 | 93 | 266 |
| from the text, as today | 75 | 133 | 469 |
| from the text, `TSQL <literal>` | 75 | 133 | 458 |

The literal costs nothing measurable. A plan is made again at each run only when a column's type is unknown without the
value.

A login compiles the dialect's grammars once per database (4 ms). Two declarations take 5 us to read, 2000 take 3.8 ms, a
name in brackets 21 us; a name of the door's own without them is only compared.

**Not checked yet**: `tsql_execute`, and the door on a connection bound by acl.
The probe with acl gave the same answers on its builds of 2026-12-09, 2026-12-24 and 2026-12-25.

## Steps

1. The statement, the closed gaps in types; the marker goes, the tests move to the literal. **Done.**
2. The door on the statement; the declarations and names by rules; the hand-written readers go. **Done.**
3. `tsql_execute`.

## Alternatives considered

- **`TSQL <batch>` without a literal**: needs the dialect's tokenizer in a composed grammar, which DuckDB does not offer,
  and we do not patch DuckDB.
- **`SET current_dialect` on the door's connections**: the connection then has one grammar, and acl's is not in it.
- **`(id := $id::INTEGER)` from the door**: one plan serves the description and the runs, but the type is said twice. It
  saves time only where a column's type depends on the value alone.
- **A STRUCT in the statement too**: it is what a function needs; a statement reads better with named arguments.
- **The door splits a batch and sends statements one by one**: a second reader of T-SQL.
