# Spec 017: ATOMIC - a text that runs whole or not at all

- **Status**: implemented
- **Date**: 2026-12-30
- **Author**: hugr-lab

## Summary

A text that begins with the word `ATOMIC` is one transaction: `EXEC ('ATOMIC QUACK INSERT ...; DELETE ...') AT srv`. The door
begins it, commits it after the last statement, and rolls it back at any error. The client gets the error itself.

## Problem

From SQL Server a text of several statements cannot be undone through a linked server. Measured with SQL Server 2025 and
MSOLEDBSQL against the door:

| What was sent | What happened |
| --- | --- |
| two `INSERT`s in one text, the second fails | the first one stays |
| the same after `QUACK` | the first one stays, and `BEGIN` is refused there (spec 005) |
| `BEGIN TRAN` in one `EXEC ... AT`, `COMMIT` in another | error 3997, then 3902: a transaction ends with its batch |
| `ROLLBACK` in the `CATCH` of SQL Server | nothing to roll back; after an error the connection was another one |
| `BEGIN TRAN` in SQL Server around the call | refused: the door has no distributed transactions |

`BEGIN TRAN ... COMMIT` within one T-SQL text works. After `QUACK`, the main way to write in bulk, there is nothing.

## Design

### The word

```sql
EXEC ('ATOMIC QUACK INSERT INTO a FROM ...; DELETE FROM b WHERE id < ?', 10) AT srv;
EXEC ('ATOMIC INSERT INTO a SELECT ... DELETE FROM b WHERE ...') AT srv;
```

- `ATOMIC`, in any case, is the first word of the text, after blanks and comments, and a blank or a comment follows it. After it
  stands T-SQL, or `QUACK` and DuckDB's SQL. Anywhere else it is a name like any other.
- The dialect reads it where it reads `QUACK`; the door never looks for the word. Places of errors are those in the whole text.
- It works in a batch, `sp_executesql` and prepared handles. The describe procedures and `SET FMTONLY ON` describe the text as
  if the word were not there, and begin nothing.
- `TSQL 'ATOMIC ...'` without a door is an error: there DuckDB runs the statements, and nobody would roll back.

### How it runs

- The dialect puts a transaction's begin before the statements and its commit after them, both marked as those of the text. The
  door begins and ends its transactions as today, on the connection of the request, and sends no `DONE` for the two: the answer
  has the counts of the client's own statements only.
- An error, a cancel or a lost client rolls back. The client gets that error, without 3997 or 3998 after it.
- An error of the commit itself is the answer of the text, and nothing is kept.
- A call within the text that fails ends the text too, although a plain T-SQL text goes on after it.
- `BEGIN`, `COMMIT`, `ROLLBACK` and `SAVE` within the text are refused before anything runs. In a text that is executed by it
  (`EXEC sp_executesql`) they are refused when it comes to them, and all is rolled back.
- `SET IMPLICIT_TRANSACTIONS ON` changes nothing for such a text.

### Within an open transaction

If the client has already begun one, the text runs inside of it and commits nothing. An error dooms the whole transaction, as
any error does today (3930 until it is rolled back): DuckDB has no savepoints.

### Limits

- DuckDB writes to one attached database per transaction. A text that writes to two fails, and writes to neither.
- What leaves DuckDB is not undone: files of `COPY`, statements sent to another server.
- `USE` and `SET` are not undone. They end where they end today.
- Rows that were sent before the error have been sent.
- What DuckDB refuses within a transaction is refused here.

## Enforcement & security

The word gives no new rights. A platform sees the statements it sees today for `BEGIN TRAN ... COMMIT`, each before it runs. If it
refuses one, all is rolled back. The contract does not change.

## Testing

**Checked** with linked servers of SQL Server 2019, 2022 and 2025 (MSOLEDBSQL): T-SQL and `QUACK`, parameters, OPENQUERY, and
`ERROR_NUMBER()` in `CATCH`, which is the error's own.

- sqllogictest: the word's place and case, comments, a column called `atomic`, places of errors, refused transactions,
  `ATOMIC QUACK`, the error without a door.
- The door's C++ test, with MARS and without: success, an error in each place, an error of the commit, a cancel, a lost client,
  parameters, prepared handles, descriptions, an open transaction, implicit transactions, a nested call, a platform's refusal.
- A linked server of SQL Server 2019, 2022 and 2025: the cases of the table above, and the number of the error in `CATCH`.

## Alternatives considered

- **`AUTO_ROLLBACK`**: names the failure only; `ATOMIC` names what the text is.
- **`BEGIN` and `COMMIT` after `QUACK`**: the client has to write both, and forgets the second. Possible later.
- **An option of the session**: a linked server's connections are pooled and reset.
- **Every text a transaction**: T-SQL keeps what went before an error, and a text that writes to two databases would fail.

## Follow-ups

None.
