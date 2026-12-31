---
description: Query and write your data lake from SQL Server, with DuckDB as a linked server. And write T-SQL in DuckDB.
license: BUSL-1.1
docs: https://hugr-lab.github.io/duckdb-tsql/
---

## SQL Server reads and writes your data lake

SQL Server sees DuckDB as one more SQL Server: a linked server. So whatever DuckDB can open, your T-SQL can use:
Iceberg, Delta, DuckLake, Parquet files on S3.

### Join the lake with your own tables

```sql
SELECT c.name, SUM(o.amount) AS total
FROM dbo.customers c
JOIN DUCK.lake.main.orders o ON o.customer_id = c.id
GROUP BY c.name;
```

### Use DuckDB's own SQL after QUACK

```sql
SELECT * FROM OPENQUERY(DUCK, 'QUACK
  SELECT region, sum(amount) AS total
  FROM read_parquet(''s3://lake/orders/*.parquet'')
  GROUP BY ALL');
```

### Write back, with parameters

```sql
EXEC ('INSERT INTO lake.main.totals VALUES (?, ?)', @day, @total) AT DUCK;
```

### Several writes, all or nothing

With `ATOMIC` as its first word a text is one transaction in DuckDB: if the `INSERT` fails, the old rows stay.

```sql
EXEC ('ATOMIC
  DELETE FROM lake.main.totals WHERE day = ?;
  INSERT INTO lake.main.totals VALUES (?, ?)',
  @day, @day, @total) AT DUCK;
```

![Object Explorer of SSMS: under Server Objects and Linked Servers, the server DUCK with its databases mart, memory and shop, their tables and views](images/ssms.png "DuckDB's databases, tables and views in the Object Explorer of SSMS")

## What you get

- **DuckDB does the heavy part.** SQL Server can hand it filters, joins and aggregates over the lake and take back
  the result.
- **The lake inside the logic you have.** Stored procedures and Agent jobs can use it.
- **Nothing to install on SQL Server.** DuckDB runs next to it, and the connection is always encrypted.
- **Services too.** DuckDB also connects to services through extensions, such as airport and vgi with the connectors
  of [Orchard by Query.Farm](https://query.farm/products/orchard/).

## Connect it to SQL Server

### 1. In DuckDB: a login and a server

```sql
CREATE SECRET mssql_reader (TYPE tsql_login,
  USER 'mssql_reader', PASSWORD '...');
CALL tsql_serve('tds://0.0.0.0:1433',
  cert := '/tls/cert.pem', key := '/tls/key.pem');
```

### 2. In SQL Server: the linked server

```sql
EXEC sp_addlinkedserver @server = 'DUCK',
  @srvproduct = '', @provider = 'MSOLEDBSQL',
  @datasrc = 'duckdb.example.com,1433',
  @provstr = 'Encrypt=yes';
-- only the logins named here may use it
EXEC sp_droplinkedsrvlogin 'DUCK', NULL;
EXEC sp_addlinkedsrvlogin 'DUCK', 'false',
  'analyst', 'mssql_reader', '...';
EXEC sp_serveroption 'DUCK', 'rpc out', 'true';
EXEC sp_serveroption 'DUCK',
  'remote proc transaction promotion', 'false';
```

---

SQL Server has to trust the certificate. More on this, and on what to set for text columns, in
[DuckDB as a linked server](https://hugr-lab.github.io/duckdb-tsql/sql-server/linked-server/).

## Good to know

- Tested as a linked server with SQL Server 2019, 2022 and 2025: reading Iceberg, Delta, DuckLake and Parquet, and
  writing to DuckLake and Iceberg.
- A schema is written by its own name in DuckDB: `main` in its own files and in DuckLake, the namespace in an
  Iceberg catalog, as in `DUCK.ice.sales.orders`. `dbo` works where the database has such a schema.
- airport and vgi were tested with small test services, not with the connectors of Orchard.
- `INSERT` goes through `EXEC ... AT`; `UPDATE` and `DELETE` also work with
  four-part names.
- There are no distributed transactions: a rollback in SQL Server does not undo a write made with
  `EXEC ... AT`. `ATOMIC` covers the text it stands in, and one database of DuckDB.
- `sqlcmd` and Microsoft's ODBC driver connect to DuckDB directly. SSMS shows it as a linked server, but cannot
  connect to it directly.
- The source is available, and it is free for your own internal use, in production too. Offering it to others, as a
  service or in a commercial product, needs a commercial license.

## T-SQL in DuckDB

It also works the other way: write T-SQL in DuckDB itself. Batch logic, such as `DECLARE` and
`IF`, and stored procedures are not supported yet.

```sql
TSQL 'SELECT TOP 2 ISNULL(NULL, i) AS v
      FROM range(5) t(i) ORDER BY v DESC';
```
