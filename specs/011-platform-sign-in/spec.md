# Spec 011: a platform signs clients in

- **Status**: accepted
- **Date**: 2026-12-26
- **Author**: hugr lab

## Summary

On its own the door knows one kind of user, the `tsql_login` secret. With a platform (duckdb-acl) the door checks nobody: it reads from the
protocol what a client presents, a password or a token, and the platform answers with a session or refuses. So Entra ID and every other way to sign
in is supported with acl only, and acl's native users (`acl_user`) are the only native users there.

## Problem

- The door takes SQL logins only. In Azure people and services sign in with Entra: SSMS and `sqlcmd` with MFA, applications with a managed identity,
  a linked server with a service principal.
- With a platform the door still checks `tsql_login` itself and passes on the claims of that secret. That is a second set of users beside acl's own,
  with their own passwords, limits and audit.
- Others can only send a login and a password, Elastic Query for one. With acl they have to be its native users.

## Design

### Who checks what

| the client presents | without a platform | with a platform |
| --- | --- | --- |
| a login and a password | a `tsql_login` secret, as today | the platform. `tsql_login` secrets are not read |
| a token | refused | the platform |
| Windows (SSPI, Kerberos) | refused | refused |

There is no way from one row or column to another: a login that the platform refuses is not looked up in a `tsql_login` secret.
`CLAIMS` of `tsql_login` goes away: only a platform read them. No release has had it.

### The contract, version 4

```cpp
enum class TdsCredentialKind : uint8_t { PASSWORD, TOKEN };

//! What a client presents, and what it says of itself
struct TdsPlatformLogin {
	TdsCredentialKind kind;
	//! From LOGIN7. With a token it may be empty, and proves nothing
	const string &login;
	//! The password or the token. The door wipes it when Open returns
	const string &credential;
	const string &database;
	const string &application;
	const string &address;
	//! When the door gives up on this login
	std::chrono::steady_clock::time_point deadline;
};

//! Where a client gets a token for this door
struct TdsTokenSource {
	string authority; // https://login.microsoftonline.com/<tenant>
	string resource;  // api://<application>
};

enum class TdsSignIn : uint8_t { OPEN, REFUSED, BUSY };

class TdsPlatform {
	//! Whether clients may present tokens. Asked for each connection
	virtual bool TakesTokens() { return false; }
	//! For a client that has no token yet. `login` helps to choose among several issuers. False: it has to bring one
	virtual bool TokenSource(const string &login, TdsTokenSource &source, string &why) { return false; }
	virtual TdsSignIn Open(const TdsPlatformLogin &login, shared_ptr<TdsPlatformSession> &session, string &why) = 0;
};

class TdsPlatformSession {
	//! Who signed in, for SUSER_SNAME() and tsql_connections()
	virtual string Name() = 0;
};
```

- `Open` is the one place of the decision. It covers what may come later without another version: a client id and a secret in the place of a login and
  a password, which acl would exchange for a token, look to the door like any password.
- `Open` runs on the client's own thread and may wait, for keys of an issuer say, until `deadline`. The limit of password checks at once is then the
  platform's (acl has four); the door's own limit is for `tsql_login`.
- `REFUSED` is error 18456 without a reason. `BUSY` is 40501, after which libraries try again. The reason goes to the log.
  A client whose check ends after the deadline is not let in.
- The door does not look into a token: signature, issuer, audience, roles and expiry are the platform's to judge.

### Tokens on the wire

- PRELOGIN: a client that sends FEDAUTHREQUIRED gets it confirmed when the platform takes tokens. The same port serves passwords and tokens.
- A client that has a token sends it in LOGIN7 (`AccessToken` of the drivers). The issuer may be any the platform trusts, Keycloak too.
- A client that has none names its workflow in LOGIN7. The door answers FEDAUTHINFO with the platform's `TokenSource`, the driver gets a token for that
  resource, and sends it as FEDAUTH_TOKEN. This is how SSMS, `sqlcmd -G`, a service principal and a managed identity work. The drivers for .NET, Java
  and Go take the resource from the server in all these modes (read in their sources, December 2026); a linked server with a service principal did on
  the bench. A linked server with a managed identity does not ask: it sends a token for
  Azure SQL in LOGIN7 (`docs/design.md`, section 7).
- Microsoft's ODBC driver, when it got the token itself, sends the zero that ends its text and counts it in the length. The door leaves it
  out: the platform gets the token alone. Without that acl refused the driver and a linked server of SQL Server 2025; with it both sign in
  through Entra with a service principal (tried 2026-12-29).
- No nonce: MS-TDS lets a client offer one in PRELOGIN, but the drivers for .NET and Java send none with a token (read in their sources), so
  the door never answers one, and refuses a token that comes with it. TLS keeps a token from being replayed off the wire.
- PRELOGIN goes before TLS, where anyone could change it. The client repeats in LOGIN7 what it was answered, and the door compares.
- FEATUREEXTACK confirms FEDAUTH.
- `tsql_login_timeout` bounds the time a client keeps the door waiting. A person who types a password and a second factor needs longer than its 15 s, so
  the wait for FEDAUTH_TOKEN has a setting of its own, `tsql_token_timeout`. The default is 300 s. Those
  who wait do not take the places of others that sign in, and are at most `tsql_max_token_waits`, by default
  half of `tsql_max_connections`. When these places are taken, the address that has the most of them gives up its first, if it still has
  at least as many as the next client's address then: one machine cannot keep the others from signing in. Otherwise the next one gets `BUSY`.
- A connection outlives its token: TDS cannot bring a new one. What ends it is the platform (`Ended`).

### MARS: one sign-in, one session

MARS sessions are several streams inside one TDS connection. They begin after the login, and nothing in them carries a user or a token. So:

- `Open` is called once for a TDS connection, whatever the number of its MARS sessions. They all are that one user.
- A MARS session that runs beside another has a DuckDB connection of its own. The door binds it to the same platform session (`Bind`), with no new
  sign-in, also when the token has expired since.
- The platform counts one session, and its end stops all of them. `sp_reset_connection` is no new sign-in either.
- What the platform keeps in its session holds for all of them: with acl, the database of a `USE` (spec 002). What belongs to one request
  goes by the request: a place in the queue by its ticket (spec 010), a decision by the DuckDB connection it runs on.
- Two TDS connections are two sign-ins and two sessions, also of the same user: a client without MARS, or a pool, opens as many as it needs.

### What acl does with it

Not part of this repository; the contract was drawn along what acl has.

- `PASSWORD`: its native user is checked (acl spec 192), and nothing else. A login it does not know is refused and never goes to an identity provider:
  a typo would carry a password there.
- `TOKEN`: the token is verified as at its other doors. acl takes tokens of the audiences its policy names. One made for
  Azure SQL (`https://database.windows.net/`) could be replayed by whoever was shown it, so a policy that names this audience, which a linked
  server with a managed identity needs, has to name the identity as well.
- `TokenSource`: the tenant and the application of the issuer that its administrator names for this door.

## Security

- Passwords and tokens reach the platform only over TLS, are held until `Open` returns, are wiped, and reach no log and no error. The platform keeps
  them out of `why`.
- A platform that throws, or is of another version, refuses. The door never falls back to its own users.
- What the client says of itself (login, application) is not proven by a token, so `tsql_connections()` shows the platform's `Name`.
- The size of a token is bounded, and its memory is counted (spec 010).

## Testing

- The C++ door tests with the toy platform: a password and a token reach it as sent; `tsql_login` is not read beside it; a token in LOGIN7 and one after
  FEDAUTHINFO; a nonce, no token source, a token too large, one that never comes; refused, busy, thrown; nothing secret in the log.
- MARS there: several sessions at once make one `Open`, each DuckDB connection is bound to that session, also after the token's expiry and after a reset;
  an ended session stops all of them; `Close` comes once.
- Without a platform: a token is refused, `tsql_login` works as before.
- The real drivers against the toy platform with a token made by the test, in CI: go-mssqldb with a token and after FEDAUTHINFO, Microsoft's ODBC
  driver with a token.
- By hand, with the owner's go-ahead since it needs Entra: SSMS, `sqlcmd -G`, a linked server with a service principal and with a managed identity,
  Power BI. Which audience Power BI asks for is not known; if it is only Azure SQL's, it signs in with a password.

## Steps

1. The contract, and passwords to the platform. **Built.**
2. Tokens. **Built.**
3. The clients with Entra.

## Alternatives considered

- **The door verifies tokens itself** against a `tsql_issuer` secret, without acl (docs/design.md 4.2): a second verifier and OIDC in this extension, for
  users who would all have the instance's rights.
- **`tsql_login` first, then the platform**: two sets of users, and a password tried in two places.
- **A method for each way to sign in**: the contract would change with each.
- **Kerberos and SSPI**: not needed in Azure; people and services have Entra there.
