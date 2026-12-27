# Spec 015: why a sign-in was refused, for a front

- **Status**: implemented
- **Date**: 2026-12-27
- **Author**: hugr lab

## Summary

Version 8 of the contract with a platform (`tds_platform.hpp`). A platform that refuses a sign-in may say that the client belongs to another
resource group, and to which ones, or that this node has no room. The door tells the client so in a form a program can read. A front
between the clients and the nodes of a cluster then takes the client to another node.

## Problem

The front of a hugr cluster gets a TDS door (hugr-platform, spec 037). It seats a client on a node, repeats the client's login there, and seats
it again in two cases only: its resource group is another one, or the node has no room (the owner, 2026-12-27). Every other refusal goes to the
client.

- **The door gives no reason.** A client of another group gets error 18456, as one with a wrong password does. The reason is only in the log.
- **`Open` has no word for it.** It answers `OPEN`, `REFUSED` or `BUSY`, and a text for the log.
- **40501 has two meanings.** The door sends it when the platform is busy and when too many clients are getting a token. A front cannot tell
  whether another node would help.

## Design

### The contract

```cpp
enum class TdsSignIn : uint8_t {
	OPEN = 0,
	REFUSED = 1,
	//! Not now: the client may try again
	BUSY = 2,
	//! The sign-in is right, and the client belongs to one of `groups`, which this node does not serve. The client is
	//! told the groups: never answered before the password or the token was checked
	OTHER_GROUP = 3,
	//! This node has no room for another session. Another node of its group may have
	NO_ROOM = 4
};

class TdsPlatform {
	virtual TdsSignIn Open(const TdsPlatformLogin &login, shared_ptr<TdsPlatformSession> &session,
	                       vector<string> &groups, string &why) = 0;
```

- `groups` are plain names, in the platform's order. The door reads them only after `OTHER_GROUP`.
- `why` goes to the log, as before, and never to the client.
- `OTHER_GROUP` without a group is `REFUSED`: there is no node to go to.
- An exception, or a value the door does not know, is `REFUSED`.

### What the client gets

| `Open` | errors | state |
| --- | --- | --- |
| `REFUSED` | 18456 | 1 |
| `BUSY` | 40501 | 1 |
| `OTHER_GROUP` | 50100, then 18456 | 1 |
| `NO_ROOM` | 40501 | 2 |

- **50100** is a number of our own, in the range that SQL Server leaves to users. No driver takes it for a passing error. Its class is 14, that of
  18456. The text is `The login belongs to another resource group: sales,eu%20north`.
- **The names** are percent-encoded, everything but RFC 3986's unreserved characters, and joined by commas: the form of `x-acl-resource-groups`, which
  the front reads at the other doors. So the list is what follows the last blank of the text, whatever a group is called.
- **18456 stays the last error**: a client that came to the node by itself has a failed login as before, with the reason in front of it.
- **The state** of 40501 tells a full node from the other cases. The number stays the one that libraries with a retry policy know as passing.
- A list too long for the text of an error ends after the last name that fits, and the log says so.

A sign-in that ends so counts in `failed_logins`, as `BUSY` does today. A front passes these errors on when it gives up.

### What does not change

A node that drains needs no word of its own: it gets no new clients, and those it has go on, as at the quack door. The door does not know whether
a front or a client signs in. A door without a platform never sends 50100 or state 2.

### The version

`TdsPlatformContract::VERSION` becomes 8. A platform of version 7 is refused as any other version is: `tsql_serve` ends with an error that names
both. There is no release with version 7, and duckdb-acl compiles tsql in.

## Enforcement & security

- **The groups are told only after a checked sign-in.** Otherwise anyone could ask which groups a login has, and whether the login exists. The door
  cannot check that: it is the platform's duty and stands in the contract. A wrong password is a bare 18456, whatever the group.
- `NO_ROOM` may come before the check, and tells only that the node is full. Then it must not depend on the login.
- The text of 50100 holds the names of groups and nothing else: no login, no `why`.

## Testing

In the door test (`test/cpp/test_door.cpp`), with the toy platform:

- each answer of `Open` over TDS 7.4 and TDS 8: the numbers, their order, the states, and the connection is closed after it;
- names with a comma, a blank, a percent sign and Cyrillic letters come back whole; an empty list; a list longer than a token;
- an exception and an unknown value are a bare 18456, and `why` is in the log and not in the answer;
- the same with a token instead of a password.

By hand (2026-12-27): `sqlcmd` over ODBC 18 shows 50100 only, go-mssqldb both errors, FreeTDS 50100 and a linked server 18456. All four end at once
and do not try again, neither after 50100 nor after 40501. duckdb-acl tests its own answers, hugr-platform its front.

## Alternatives considered

- **TDS's own routing answer** (ENVCHANGE 20): it sends the client to another address, and clients cannot reach the nodes. It names one server, not groups.
- **A feature in LOGIN7** by which a front asks for reasons: nothing is told that a checked client may not know, so nobody has to ask.
- **The groups in the text of 18456**: drivers and people read that text, and a front would have to search it.
- **A number of our own for a full node too**: drivers would no longer try again by themselves.

## Follow-ups

- The client's address behind a front, for the audit. It concerns all doors of a node.
