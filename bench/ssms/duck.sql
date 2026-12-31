-- SQL Server reads DuckDB through the door: DOOR and DOOR_PASSWORD come from the environment
SET NOCOUNT ON;
IF EXISTS (SELECT 1 FROM sys.servers WHERE name = 'DUCK') EXEC sp_dropserver 'DUCK', 'droplogins';
EXEC sp_addlinkedserver @server = 'DUCK', @srvproduct = '', @provider = 'MSOLEDBSQL', @datasrc = '$(DOOR)',
  @provstr = 'Encrypt=Mandatory;TrustServerCertificate=yes';
EXEC sp_addlinkedsrvlogin 'DUCK', 'false', NULL, 'reader', '$(DOOR_PASSWORD)';
EXEC sp_serveroption 'DUCK', 'rpc out', 'true';
EXEC sp_serveroption 'DUCK', 'collation compatible', 'true';
GO
PRINT '== the connection'; EXEC sp_testlinkedserver N'DUCK';
PRINT '== version'; EXEC ('SELECT @@VERSION AS version') AT DUCK;
PRINT '== databases'; EXEC sp_catalogs DUCK;
PRINT '== tables'; EXEC sp_tables_ex DUCK, @table_catalog = 'shop';
PRINT '== columns'; EXEC sp_columns_ex DUCK, 'orders', 'sales.eu', 'shop';
PRINT '== four-part names'; SELECT * FROM DUCK.shop.main.customers;
PRINT '== a nested schema'; SELECT * FROM DUCK.shop.[sales.eu].orders WHERE id = 2;
PRINT '== its namesakes'; SELECT * FROM DUCK.shop.sales.orders; SELECT * FROM DUCK.shop.[archive.eu].orders;
PRINT '== a join of two databases, grouped';
GO
SET SHOWPLAN_TEXT ON;
GO
SELECT k.name, COUNT(*) AS n, SUM(n.amount) AS total FROM DUCK.shop.main.numbers n JOIN DUCK.mart.main.kinds k ON n.kind = k.kind
WHERE n.id < 5000 GROUP BY k.name;
GO
SET SHOWPLAN_TEXT OFF;
GO
SELECT k.name, COUNT(*) AS n, SUM(n.amount) AS total FROM DUCK.shop.main.numbers n JOIN DUCK.mart.main.kinds k ON n.kind = k.kind
WHERE n.id < 5000 GROUP BY k.name ORDER BY k.name;
PRINT '== parameters of EXEC AT'; DECLARE @d decimal(18, 4) = 12.3456, @s nvarchar(20) = N'привет';
EXEC ('SELECT ? AS d, ? AS s', @d, @s) AT DUCK;
PRINT '== rows as JSON'; DECLARE @rows TABLE (id int, name nvarchar(50), amount decimal(18, 4));
INSERT @rows VALUES (1, N'один', 1.5), (2, N'two', NULL);
DECLARE @j nvarchar(max) = (SELECT id, name, amount FROM @rows FOR JSON PATH, INCLUDE_NULL_VALUES);
EXEC ('QUACK INSERT INTO shop.target FROM (SELECT unnest(from_json(?::JSON,
  ''[{"id":"INTEGER","name":"VARCHAR","amount":"DECIMAL(18,4)"}]''), recursive := true))', @j) AT DUCK;
SELECT * FROM DUCK.shop.main.target ORDER BY id;
GO
