# Serving

`tsql_serve` opens a TDS server - the door - in the DuckDB process. Clients see it as a SQL Server.

```sql
CREATE SECRET reader (TYPE tsql_login, USER 'reader', PASSWORD '...');
CALL tsql_serve('tds://127.0.0.1:1433', cert := '/tls/cert.pem', key := '/tls/key.pem');
```

- **The address** has no default. `0.0.0.0` listens on every interface. Port 0 takes a free one; the answer names it.
- **The certificate and the key** are files in PEM format, both required, the key without a password. The file of the certificate may hold
  its chain.
- There may be several doors in one process.

`CALL tsql_stop('tds://127.0.0.1:1433')` interrupts what runs, rolls back and closes the connections. Closing the database does the same.

## A renewed certificate

The door looks at its files again every 60 seconds, the setting `tsql_certificate_refresh`. New connections get the new certificate, open ones go
on. So a certificate that cert-manager, an ACME client or a script renews in place needs nothing more, also after
`SET enable_external_access = false`.

- A pair that does not fit, or a file that is missing, changes nothing: the door keeps the certificate it has. DuckDB's log gets a warning
  once the next look finds the same, and `tsql_doors()` shows the reason in `certificate_error`.
- Files that are not on this machine (`https://`, `s3://`) are read once.
- `tsql_doors()` shows until when the certificate is valid and since when the door has it. An expired one is served all the same.

A program that gets the certificate by itself can hand it over in a secret instead of files:

```sql
CREATE SECRET door (TYPE tsql_certificate, CERT '-----BEGIN CERTIFICATE-----...', KEY '-----BEGIN PRIVATE KEY-----...');
CALL tsql_serve('tds://127.0.0.1:1433', secret := 'door');
CREATE OR REPLACE SECRET door (TYPE tsql_certificate, CERT '...', KEY '...');   -- the renewed one
```

The door notices the replaced secret within the same time. What to know about the key in it: [Security](security.md).

## Logins

A `tsql_login` secret is a user of the door. It keeps a scrypt verifier and not the password, so nobody can read the password back.

- `CREATE PERSISTENT SECRET` keeps the login over a restart, as for any secret of DuckDB.
- To change a password: `CREATE OR REPLACE SECRET`.
- Without a `tsql_login` secret nobody gets in.
- A refused client sees error 18456 with no reason. The reason is in DuckDB's log: `CALL enable_logging(level := 'warning', storage := 'memory')`,
  then `FROM duckdb_logs`.

Entra ID and other tokens are for an extension that decides about clients, such as an access control: see [Embedding](embedding.md).
On its own the door refuses them, and Windows authentication always.

## Who is connected

```sql
FROM tsql_connections();   -- a row for each client: login, database, program, address, idle or running
FROM tsql_doors();         -- a row for each door: connections, requests by outcome, rows, bytes
```

Neither shows the text of a statement, and neither can be called by a client of the door. The columns are in
[Functions](reference/functions.md).

## What a client has

- Its own DuckDB connection, and one more for each MARS session.
- The database it named at sign-in, else DuckDB's current one. `USE` changes it.
- The time zone UTC, so `GETDATE()` is in UTC, as in Azure SQL. `QUACK SET TimeZone = '...'` changes it until the connection is reset.
- Transactions. An error inside of one ends its use, as with `XACT_ABORT ON`: what follows is error 3930 until the client rolls back.

## Memory

What the door holds for requests and answers is counted by DuckDB: `memory_limit` holds for it, and `duckdb_memory()` shows it under
`EXTENSION`. Without memory a client gets error 701 and keeps its connection. A client that does not read its answer costs one piece of rows,
and its query stands still.

Queries are not limited by login: one client may use all threads and memory of the process.

The sizes and times are [settings](reference/settings.md), which a door reads when it starts.
