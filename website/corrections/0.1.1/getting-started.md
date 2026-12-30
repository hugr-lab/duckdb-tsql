# Getting started

## Load the extension

A release is for one version of DuckDB, which its notes name: 2.0.1 for 0.1.1. Install it from hugr lab's extension repository, which DuckDB
has to be told about once:

```sql
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY hugr WITH PREFIX 'https://extensions.hugr-lab.com/stable';
INSTALL tsql FROM hugr;
```

Then, in every session that uses it:

```sql
LOAD tsql FROM hugr;
```

Keep `FROM hugr`: a plain `LOAD tsql` does not look in this repository. DuckDB does not need `-unsigned` for it.

Release candidates and early access builds are available only from this repository, and only by their version:
`INSTALL tsql FROM hugr VERSION '<version>'`.

### From the community repository

DuckDB knows its community repository without any setting. A new release appears there later than in ours:

```sql
INSTALL tsql FROM community;   -- once
LOAD tsql;
```

### From an archive

Without access to the repository, download the archive for your platform from the
[releases](https://github.com/hugr-lab/duckdb-tsql/releases) and unpack it. `SELECT platform FROM pragma_platform()` in DuckDB says which
platform it is. DuckDB has not signed this file, so it takes it only when started with `-unsigned`:

```sh
unzip tsql-0.1.1-linux_amd64.zip
duckdb -unsigned
```

```sql
INSTALL './tsql.duckdb_extension';   -- once
LOAD tsql;
```

Keep the name of the file: DuckDB takes the extension's name from it. To build it yourself, see [Development](development.md).

## Run T-SQL

```sql
CREATE TABLE customers (id INTEGER, name VARCHAR, region VARCHAR, total DOUBLE);
INSERT INTO customers VALUES (1, 'Ann', 'north', 150), (2, 'Bob', 'north', NULL), (3, 'Cid', 'south', 20);

TSQL $$SELECT TOP 2 [name], ISNULL(total, 0) AS total, IIF(total > 100, 'vip', 'regular') AS tier
FROM dbo.customers WHERE region = @region ORDER BY total DESC$$ (region := 'north');
```

| name | total | tier |
| --- | --- | --- |
| Ann | 150.0 | vip |
| Bob | 0.0 | regular |

`tsql_transpile` shows what a text becomes in DuckDB's SQL:

```sql
SELECT tsql_transpile('SELECT TOP 5 * FROM [dbo].[orders] WHERE created >= DATEADD(month, -1, GETDATE())');
-- SELECT * FROM main.orders WHERE (created >= (current_localtimestamp() + to_months(-1))) LIMIT 5
```

## Open a server

The server always encrypts, so it needs a certificate. For a trial on one machine a self-signed one will do:

```sh
openssl req -x509 -newkey rsa:2048 -nodes -keyout key.pem -out cert.pem -days 30 -subj /CN=localhost
```

```sql
CREATE SECRET reader (TYPE tsql_login, USER 'reader', PASSWORD 'a long password');
CALL tsql_serve('tds://127.0.0.1:1433', cert := 'cert.pem', key := 'key.pem');
```

:::warning
Everybody who signs in has all the rights of this DuckDB process, its files and secrets included. See [Security](security.md).
:::

Connect with [sqlcmd](https://github.com/microsoft/go-sqlcmd) from another terminal. `-C` accepts the self-signed certificate:

```sh
SQLCMDPASSWORD='a long password' sqlcmd -S tcp:127.0.0.1,1433 -U reader -C -Q "SELECT TOP 1 name FROM dbo.customers ORDER BY id"
```

Back in DuckDB:

```sql
FROM tsql_connections();             -- who is signed in
CALL tsql_stop('tds://127.0.0.1:1433');
```

Next: [make it a linked server of SQL Server](sql-server/linked-server.md).
