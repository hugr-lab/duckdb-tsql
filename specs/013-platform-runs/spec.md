# Spec 013: a platform sees which request runs where

- **Status**: implemented
- **Date**: 2026-12-27
- **Author**: hugr lab

## Summary

Versions 5 and 6 of the contract with a platform (`tds_platform.hpp`). The door tells the platform which request runs on which DuckDB connection, so that
the platform can hold a statement back once DuckDB has planned it and its memory is known. A request says whether it was cancelled, and takes the
time of such a wait into its numbers. A platform may refuse that a door starts.

## Problem

duckdb-acl, which has tsql built in (spec 012), queues queries by the memory they need. With version 4 it cannot do so for the clients of the door:

- **`Admit` comes before the text is parsed.** How much memory a query takes is known only from its plan. DuckDB offers a place after the
  planning and before the execution: the hook `get_result_collector` of a connection, on the thread that submits the statement. There a platform
  sees a `ClientContext`, and nothing says which request that is. With MARS a session has several.
- **The hook is called for the door's own statements too**: `USE` of the login's database, BEGIN, COMMIT, dropping temporary tables. A COMMIT that waits in a
  queue keeps the memory which the queue waits for.
- **A cancel may be lost.** The door interrupts the connection once, and DuckDB forgets an interrupt that comes before the statement began. Today that
  costs nothing, since the door looks again when `Submit` returns. With a wait inside of `Submit` the client's cancel would wait with it.
- **Such a wait is counted as work**: the time in the queue stays 0, and the time to the first row contains it.
- **`DoorStarts` returns nothing.** A platform that is not ready, or whose policy forbids this address, can only refuse each client.

## Design

### The run of a statement

```cpp
class TdsPlatformSession {
	//! A statement of an admitted request is about to be submitted on this connection, on this thread
	virtual void BeginRun(ClientContext &context, const shared_ptr<TdsTicket> &ticket) {
	}
	//! It is over, and its rows are read or complete. Exactly once for each BeginRun
	virtual void EndRun(ClientContext &context) {
	}
```

- **Which statements**: each one of a batch or a call that has a place (`Admit`), prepared ones too. A text of three statements has three runs, one
  after another, all with the ticket of the request.
- **Which not**: whatever a COMMIT, a rollback or the door itself needs - transactions, `SET` and `USE`, the arguments of an `EXEC`, the describe procedures
  and `SET FMTONLY`, which plan and do not run, everything between `BeginInternal` and `EndInternal`, all requests without a place. For a platform: a hook
  called on a connection without a run does not wait. `SET VARIABLE` whose value is computed - anything but a constant or a parameter - is a query and has a
  run.
- **Where**: after the door has the connection for the statement, and after the BEGIN of `SET IMPLICIT_TRANSACTIONS ON`; before `Submit`.
- **The end**: when the answer is read to its end, cut short or failed. In the transaction of a MARS client, where the result is completed before it is
  sent, when it is complete: then the connection goes to the next one. Always before `Leave`.
- One connection has one run at a time. Runs on different connections overlap, those of one ticket do not.
- Neither call may run a query on the context. What they throw is ignored, as in `EndInternal`: after a `BeginRun` that threw comes its `EndRun`.

The platform keeps the ticket for the context until `EndRun`. It must not take the context from the connection where it set its hook: the door copies
`ClientConfig`, and the hook in it, between the connections of a session. The hook's own argument is the right one.

### The ticket

```cpp
class TdsTicket {
	//! Nobody wants the answer any more: the client cancelled or left, the platform took the place back or ended the
	//! session, the door stops. Stays true
	virtual bool Cancelled() const = 0;
	//! Only on the thread of the run, between BeginRun and EndRun: the platform let it wait for that long
	virtual void Waited(std::chrono::microseconds time) = 0;
```

- `Cancelled()` is true from the moment the door knows, also when the interrupt came too early for DuckDB. After `Leave` it is true as well. A
  platform that waits looks at it and at `context.IsInterrupted()`, which also tells that a rollback in another MARS session ends this statement.
  Nothing wakes a wait of the platform's own: it looks from time to time.
- `Waited` adds to `TdsUsed::queued`. The numbers of the door, requests that run and that wait, do not change: they count the wait for `Admit`.
- **`BesideAnother()` tells the present state.** Today it is what it was at the last `Admit`: a request that got its place alone says
  "no" for good, also when a second one has come. Two requests of one client may wait for each other, over the client that reads one answer
  first. So the rule of `Admit` holds for a wait in a run too: beside another one it does not wait.

`TdsUsed::first_row` becomes the time to the first row **without** the time in the queue. Until now it contained it, and with a wait before a later statement of
a batch nobody could subtract it any more.

### A refusal in a run

Added with version 6. A platform whose queue is full refuses a planned statement by an exception from the hook, and the client got error 50000.

```cpp
class TdsTicket {
	//! Only on the thread of the run: the queue has no place for the planned statement, which must fail now
	virtual void Refuse(const string &why) = 0;
```

- The platform calls it in the hook and throws. The client gets `why`, not the text of the exception, and nothing else of the request runs, as after
  a refusal of `Admit`. The outcome is `REFUSED`. When the statement does not fail, the call counts for nothing.
- The error is 40501, class 17, after which libraries run the request again by themselves. It is 50000 when that would not be safe: a
  statement other than `USE` or a `SET` without a run of the same request is done already, or the open transaction is lost.
- Whether the transaction lives on is decided by the type of the exception (`Exception::InvalidatesTransaction` in DuckDB): `RESOURCE_IN_USE` leaves it alive,
  `INVALID_INPUT` and `INTERRUPT` do not.

### The start of a door

```cpp
class TdsPlatform {
	//! A door of the database is about to take clients. False: it does not start, and `why` is the error of tsql_serve
	virtual bool DoorStarts(const shared_ptr<const TdsDoorView> &door, string &why) {
		return true;
	}
```

- It is called when the door has its port, since only then the address is known when port 0 was asked for, and before any client is accepted.
  `TdsDoorNumbers::open` is false until the platform agreed. The call may not use the functions of the door: `tsql_serve` holds their lock.
- After false, or an exception, `tsql_serve` ends with the error, the port is free again, and neither `tsql_doors()` nor `tsql_stop` knows the door. Today an
  exception is ignored and the door starts.
- `why` goes to the one who called `tsql_serve`, not to the log only as with other refusals: an administrator, who has to know. So it must
  hold no secret.

### The version

`TdsPlatformContract::VERSION` becomes 5, and 6 with `Refuse`. `DoorStarts` has another signature and the ticket new functions, so a platform of version 4 is refused as
any other version is: `tsql_serve` ends with an error that names both. There is no release with version 4, and duckdb-acl compiles tsql in.

## Enforcement & security

- A door never starts against the platform: an exception in `DoorStarts` is a refusal.
- The runs are for a queue, not for rights. A platform must not decide by them whether a statement is allowed: statements without one run too.
- The ticket still carries no text. `Cancelled` tells nothing of a client that the platform does not see by itself.
- A platform that waits in a run holds a thread of the door, DuckDB's transaction of that statement and, within a transaction of a MARS client, the
  connection that its other requests need. How long is the platform's to limit, as in `Admit`.

## Known limits

- For a query that DuckDB expands into several statements it calls the hook only for the one that returns the rows.
- For a prepared statement (`sp_execute`) the hook gets the type `EXECUTE_STATEMENT`, not that of the statement which was prepared.
- A run covers one statement: its place in the memory queue is not kept for the next one of the same text.

## Testing

In the door test (`test/cpp/test_door.cpp`), with a toy platform that sets a hook on every connection and waits in it:

- each statement of a batch, `sp_executesql` and `sp_execute` has one run with the right ticket, with MARS on two connections at once; BEGIN, COMMIT,
  `USE`, `SET`, a reset, the login and the describe procedures have none;
- as many ends as beginnings, and each before `Leave`: after a complete answer, an error in the plan and in the middle of the rows, a cancel, a client
  that left, `YieldPlace`, a door that stops;
- a cancel ends the wait, also one that comes before DuckDB began the statement; the end of the session and `YieldPlace` do too;
- a rollback in one MARS session ends the wait of another in the same transaction;
- `BesideAnother()` of a request that has its place turns true when a second one gets one, and false when that one is gone;
- a wait of a known length is in `queued` and not in `first_row`, in the first and in a later statement;
- a refusal in a run: 40501 for a batch, a call and a prepared statement, 50000 after another statement and in a transaction that is lost, nothing
  runs after it, and the transaction can go on and commit;
- `DoorStarts` that refuses and that throws: the error of `tsql_serve`, no door in `tsql_doors()`, the same port can be served right after;
- the same under ASan and TSan.

The speed of short queries over a door without a platform is measured before and after: nothing is called there, so it must not change.

## Alternatives considered

- **The ticket in `ClientContext::registered_state`**, for the platform to look up: a second way beside the contract, by a name and a type that both
  have to agree on.
- **`Admit` with the plan**: the door would plan each statement and ask before it runs. DuckDB has no such stop outside of its hook, and the door would have to keep
  the plan itself.
- **One call, with a null ticket for the end**: the same, but the end reads like a request that is missing.
- **Asking the platform before the port is taken**: with port 0 there is no address to decide about.
- **A call that decides each statement of a text** before it runs: not needed. duckdb-acl refuses texts of several statements for now, and later makes one
  statement of them.

- **An entry in the exception's `ExtraInfo`** for a refusal: a name that both sides have to agree on, beside the contract.

## Steps

1. The contract, the door, the tests, the header's rules and the page [Embedding](../../website/docs/embedding.md).
2. The refusal in a run.

## Follow-ups

- A renewed certificate for new connections without a restart of the door, also after `SET enable_external_access = false`.
- The front of a hugr cluster, one connection to one: a spec of its own.
