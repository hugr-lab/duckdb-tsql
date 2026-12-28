# Clients

| Client | State |
| --- | --- |
| [SQL Server linked server](sql-server/linked-server.md) | checked by hand with SQL Server 2019, 2022 and 2025 |
| `sqlcmd` (the Go one), go-mssqldb | tested on every change, against answers recorded from SQL Server 2025 |
| ODBC | the same, with Microsoft's driver from Python |
| FreeTDS (pymssql) | the same |
| SqlClient (.NET), JDBC | checked with a prototype of the server, not with every change |
| SSMS connected directly | does not work: it needs SQL Server's system catalog. It shows DuckDB as a linked server |
| Power BI | not tried |
| Azure SQL Elastic Query | its statements were recorded and run; not tried against a live database |

The server speaks TDS 7.4 and TDS 8 (`Encrypt=Strict`), always over TLS. MARS works.

## sqlcmd

```sh
SQLCMDPASSWORD='...' sqlcmd -S tcp:duckdb.example.com,1433 -U reader -d sales -Q "SELECT TOP 5 * FROM dbo.orders"
```

Add `-C` for a self-signed certificate.

## ODBC

```text
Driver={ODBC Driver 18 for SQL Server};Server=tcp:duckdb.example.com,1433;Database=sales;UID=reader;PWD=...;Encrypt=yes
```

Add `TrustServerCertificate=yes` for a self-signed certificate.

## Go

```go
db, err := sql.Open("sqlserver", "sqlserver://reader:...@duckdb.example.com:1433?database=sales")
```

Add `&TrustServerCertificate=true` for a self-signed certificate.

## Parameters

Parameterized calls and prepared statements work, and the declared type of a parameter counts. Not supported: OUTPUT parameters,
table-valued parameters, bulk copy, server cursors, Always Encrypted.
