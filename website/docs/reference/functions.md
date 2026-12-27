# Functions

| Function | What |
| --- | --- |
| `tsql_transpile(text)` | the T-SQL text as DuckDB's SQL, without running it |
| `tsql_version()` | the version of the extension |
| `CALL tsql_serve(uri, cert := ..., key := ...)` | opens a [door](../serving.md); returns its address |
| `CALL tsql_serve(uri, secret := ...)` | the same with the certificate of a [secret](#the-secret-tsql_certificate) |
| `CALL tsql_stop(uri)` | closes it |
| `FROM tsql_connections()` | the clients that are signed in |
| `FROM tsql_doors()` | what each door does and did |

The four functions of the door cannot be called through a door.

Other functions with the prefix `tsql_` are what the dialect writes into a query, `tsql_add` for the `+` of T-SQL for one. They are seen in
the output of `tsql_transpile` and may change with any version: do not call them yourself.

## tsql_connections

| Column | |
| --- | --- |
| `id` | a number that is never used again |
| `spid` | what the client sees as `@@SPID` |
| `login` | the user |
| `database` | the client's current database |
| `client` | the program, by what it says of itself |
| `address` | where it comes from |
| `state` | `idle` or `running` |
| `started` | when it signed in |

## tsql_doors

| Column | |
| --- | --- |
| `address` | the address of the door |
| `connections`, `running`, `waiting` | now: clients, their requests that run, and those that wait for a place |
| `bytes_held` | now: the memory held for clients |
| `connections_total`, `failed_logins` | since the start |
| `requests_complete`, `requests_cancelled`, `requests_yielded`, `requests_refused`, `requests_failed` | requests since the start, by how they ended |
| `out_of_memory` | refusals for lack of memory, error 701 |
| `rows_sent`, `bytes_in`, `bytes_out` | since the start |
| `certificate_expires`, `certificate_taken` | until when the certificate is valid, and since when the door has it |
| `certificate_error` | why the last renewal was not taken: `unreadable`, `certificate_unparsable`, `key_unparsable`, `key_mismatch`, `refused_by_door`; empty when nothing is wrong |

`waiting`, `requests_yielded` and `requests_refused` are for a door with a platform that [queues requests](../embedding.md).

## The secret tsql_login

```sql
CREATE SECRET reader (TYPE tsql_login, USER 'reader', PASSWORD '...');
```

| Parameter | |
| --- | --- |
| `USER` | the login |
| `PASSWORD` | the password; only its verifier is kept |
| `VERIFIER` | in place of `PASSWORD`: a verifier made elsewhere, `$scrypt$ln=14,r=8,p=5$<salt>$<hash>` |

## The secret tsql_certificate

```sql
CREATE SECRET door (TYPE tsql_certificate, CERT '-----BEGIN CERTIFICATE-----...', KEY '-----BEGIN PRIVATE KEY-----...');
```

| Parameter | |
| --- | --- |
| `CERT` | the certificate in PEM format, its chain after it |
| `KEY` | its private key in PEM format, without a password |

A pair that does not fit is refused.
