---
slug: /
---

# duckdb-tsql

T-SQL for DuckDB, in one extension, `tsql`:

- **A dialect.** T-SQL is parsed by DuckDB's own parser into DuckDB's own statements: `TOP`, `[name]`, `@variables`, `ISNULL`,
  `CONVERT`, `MERGE` and the rest, with SQL Server's answers where DuckDB's would silently be others.
- **A TDS server.** SQL Server reads DuckDB as a linked server; `sqlcmd` and the SQL Server drivers connect to it directly.

```sql
LOAD tsql;

TSQL $$SELECT TOP 2 [name], ISNULL(total, 0) AS total,
       IIF(total > 100, 'vip', 'regular') AS tier
FROM dbo.customers WHERE region = @region ORDER BY total DESC$$ (region := 'north');
```

And from SQL Server:

```sql
SELECT c.name, r.total
FROM dbo.customers c
JOIN OPENQUERY(duckdb, 'QUACK SELECT customer_id, sum(amount) AS total
                        FROM sales.main.orders GROUP BY ALL') r
  ON r.customer_id = c.id;
```

:::note Status
The extension is young: 0.1.0, for DuckDB 2.0.1, is its first release. [Getting started](getting-started.md) shows how to install it. What
does not work yet is listed in [Limitations](reference/limitations.md).
:::

## Where to start

- [Getting started](getting-started.md): T-SQL in DuckDB, then a server that `sqlcmd` connects to.
- [The dialect](dialect.md): the `TSQL` statement, variables, what `dbo` means.
- [QUACK](quack.md): DuckDB's own SQL in a place that takes T-SQL.

## SQL Server

- [Linked server](sql-server/linked-server.md): the set-up, four-part names, `OPENQUERY`, `EXEC ... AT`, the tree in SSMS.
- [Recipes](sql-server/recipes.md): keep an answer in a table, join it, pass keys and rows to DuckDB.

## The server

- [Serving](serving.md): start and stop, logins, certificates, who is connected, memory.
- [Clients](clients.md): what connects, and how.
- [Security](security.md): what a login may do. **Read it before you open a port.**

## License

[Business Source License 1.1](https://github.com/hugr-lab/duckdb-tsql/blob/main/LICENSE): free for your own internal use, in
production too. A commercial license is needed to offer it as a hosted service, or to make it a part of a product that you offer
commercially: [info@hugr-lab.com](mailto:info@hugr-lab.com). Each version becomes Apache-2.0 four years after its release.
