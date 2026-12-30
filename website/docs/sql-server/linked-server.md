# DuckDB as a linked server

SQL Server names DuckDB's tables in its queries, joins them with its own, and sends DuckDB whole statements. Checked with SQL Server 2019,
2022 and 2025 and their provider MSOLEDBSQL.

## Set up

DuckDB [serves](../serving.md) on an address that SQL Server reaches, with a login:

```sql
CREATE SECRET mssql_reader (TYPE tsql_login, USER 'mssql_reader', PASSWORD '...');
CALL tsql_serve('tds://0.0.0.0:1433', cert := '/tls/cert.pem', key := '/tls/key.pem');
```

In SQL Server:

```sql
EXEC sp_addlinkedserver @server = 'duckdb', @srvproduct = '', @provider = 'MSOLEDBSQL',
     @datasrc = 'duckdb.example.com,1433', @provstr = 'Encrypt=yes';
EXEC sp_droplinkedsrvlogin 'duckdb', NULL;                                     -- the mapping SQL Server made for everybody
EXEC sp_addlinkedsrvlogin 'duckdb', 'false', 'analyst', 'mssql_reader', '...'; -- one for each login that may use it

EXEC sp_serveroption 'duckdb', 'rpc out', 'true';                              -- EXEC ... AT
EXEC sp_serveroption 'duckdb', 'remote proc transaction promotion', 'false';   -- INSERT ... EXEC ... AT
EXEC sp_serveroption 'duckdb', 'collation compatible', 'true';                 -- see below
```

- **Who may use it**: the logins of SQL Server that you name, `analyst` here. With `NULL` instead of a name the mapping is for every
  login of that SQL Server, also those created later: each of them reads and writes in DuckDB as `mssql_reader`, and with `rpc out` runs any
  statement there. Without a mapping a login gets error 7416.
- **The certificate** has to be one that SQL Server's machine trusts, for the name in `@datasrc`. For a trial with a self-signed one add
  `TrustServerCertificate=yes` to `@provstr`.
- **`collation compatible`** says that the other side compares text as this one does; without it SQL Server compares text itself and
  fetches the rows to do so. DuckDB compares text by its bytes: set the option only if a binary comparison is what you want.
- **SQL Server 2019 and 2022**: write `Encrypt=yes`, which every version knows; 2022 refuses `Encrypt=Mandatory`. They have one difference
  with text that is not Latin: in `SELECT name ... UNION ALL SELECT 'x' ...`, sent to DuckDB as a whole, a `name` with a declared length
  comes back as `???`. Write `N'x'`.

## Four ways to ask

| | Good for |
| --- | --- |
| `SELECT ... FROM duckdb.sales.main.orders` | tables in ordinary queries; SQL Server decides what to send |
| `OPENQUERY(duckdb, '...')` | a query you write yourself, used as a table: in FROM, JOIN, SELECT INTO |
| `EXEC ('...', @a) AT duckdb` | anything, with parameters; all of it runs in DuckDB |
| `INSERT INTO t EXEC (...) AT duckdb` | keep the answer of the third one |

`OPENQUERY` takes a literal only, no variable and no parameter. `EXEC` cannot stand in FROM. The [recipes](recipes.md) show the way
round both.

A text in `OPENQUERY` and `EXEC ... AT` is T-SQL, or DuckDB's SQL after the word [`QUACK`](../quack.md).

## Four-part names

`server.database.schema.table`: the database is one attached in DuckDB, the schema is written by
its own name, `main` in DuckDB's own files. `dbo` works only where the database [has such a schema](../dialect.md#schemas); otherwise it is
error 7314.

```sql
SELECT c.name, SUM(o.amount) AS total
FROM duckdb.sales.main.customers c JOIN duckdb.sales.main.orders o ON o.customer_id = c.id
GROUP BY c.name;
```

SQL Server sends joins, filters, groups and aggregates over DuckDB's tables as one statement, also when they are in several databases of the
same linked server. What it computes itself after it has fetched the rows, among others: `LIKE`, `ROUND`, `SUBSTRING`, `DATEADD`.
The execution plan shows the text sent, in the operator *Remote Query*. To have a query run in DuckDB for certain, write it in `OPENQUERY` or
`EXEC ... AT`.

- Without a schema, `duckdb.sales..orders`, it is error 7313.
- `INSERT` into a four-part name is refused; write it in `EXEC ... AT`.
- Text columns arrive as `varchar(max)`, which SQL Server reads much slower than `varchar(n)`, from its own tables too: 20,000 rows with one
  such column took 325 ms, and 52 ms with the length declared. For large answers make a view in DuckDB that states it:
  `CREATE VIEW customers_n AS SELECT id, name::TSQL_VARCHAR(100) AS name FROM customers`.

## Large answers

SQL Server takes the rows of a linked server one by one, whatever the source, and that is what most of the time goes to:

- Ask for the columns you need. On one machine SQL Server 2025 read 2.7 million rows a second with one `int` column, 1.6 million with four and
  0.7 million with sixteen.
- Give text a length, see above.
- Let DuckDB do the work: filter and aggregate in `OPENQUERY` or `EXEC ... AT`.
- Keep the two servers close. SQL Server lets only four packets be on their way to it, so the time of a round trip limits the speed: with one
  more millisecond the same query was 1.4 to 1.8 times slower. `Packet Size` in the provider string changes nothing; the extension already
  chooses a large one.

## The tree in SSMS

Connect SSMS to SQL Server and open *Server Objects → Linked Servers → duckdb → Catalogs*: the databases, tables and views of
DuckDB. A nested schema is shown as `a.b`. `sp_catalogs`, `sp_tables_ex` and `sp_columns_ex` answer too.

SSMS connected to DuckDB itself does not work: see [Limitations](../reference/limitations.md).

## Errors

An error of DuckDB comes with its message and SQL Server's number where there is one, and `TRY ... CATCH` catches it.

- **`Column 'Col1003' holds NaN, which SQL Server has no value for`**: SQL Server has neither NaN nor infinity. In a query over four-part names
  the name is one that SQL Server made up; in `OPENQUERY` and `EXEC ... AT` it is the column's own. Leave such rows out, or
  replace the value. A large answer may have sent rows before it meets the value and ends with the error.
- **`Distributed transactions are not supported`**: turn off `remote proc transaction promotion`, as above.
- **7215**: [braces](../quack.md#braces-in-exec--at) in the text.
