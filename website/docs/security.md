# Security

:::danger Every login has all the rights of the DuckDB process
On its own the door knows who a client is, and not what it may do. Whoever signs in can read and write every attached database and
every file the process can reach, and use its secrets. Give a login only to somebody to whom you would give the process itself.
:::

To let clients see less:

- Run a DuckDB process of its own for them, with only the data they may see, under a user of the system with few rights.
- Attach databases with `READ_ONLY`.
- Turn off what the process does not need. `tsql_serve` reads its certificate and DuckDB reads persistent secrets from files, so do this
  last, and have the secrets read before:

```sql
CALL tsql_serve('tds://127.0.0.1:1433', cert := '/tls/cert.pem', key := '/tls/key.pem');
SELECT count(*) FROM duckdb_secrets();   -- reads them; otherwise no login can be checked any more
SET enable_external_access = false;
SET lock_configuration = true;
```

After that nobody opens another door in this process either.

Rights for each client come from an extension that decides about the door's clients, over a [contract in C++](embedding.md).

## The network

- The connection is always encrypted, with TLS 1.2 or 1.3. There is no switch for plain text.
- Listen on `127.0.0.1` or a private address where you can. A door on a public one is open to anybody who guesses.
- **Guessing is limited by the price of a check only**: four passwords are checked at a time, some 35 a second for the whole door on a fast
  machine. No login and no address is ever blocked, so nobody can lock a user out. Use long random passwords, and block at the firewall by
  what the log says: a refused login is logged with its address.

## What is kept and what is logged

- A `tsql_login` secret holds a verifier, not the password.
- Passwords and tokens never reach a log or an error message.
- `tsql_connections()` and `tsql_doors()` show no text of a statement.
- `tsql_serve`, `tsql_stop`, `tsql_connections` and `tsql_doors` cannot be called by a client of the door.
