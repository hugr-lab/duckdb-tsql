-- A linked server that leads back to this server: the capture then shows both what SSMS asks and what goes to the other side
IF EXISTS (SELECT 1 FROM sys.servers WHERE name = 'LOOP') EXEC sp_dropserver 'LOOP', 'droplogins';
EXEC sp_addlinkedserver @server = 'LOOP', @srvproduct = '', @provider = 'MSOLEDBSQL', @datasrc = 'localhost',
  @provstr = 'Encrypt=Optional;TrustServerCertificate=yes';
EXEC sp_addlinkedsrvlogin @rmtsrvname = 'LOOP', @useself = 'true';
EXEC sp_serveroption 'LOOP', 'rpc out', 'true';
GO
EXEC sp_testlinkedserver N'LOOP';
SELECT COUNT(*) FROM LOOP.shop.sales.orders;
