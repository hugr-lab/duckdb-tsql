EXEC master.dbo.sp_serveroption N'DUCK', 'collation compatible', 'true';
SELECT id, name FROM DUCK.capdb.dbo.t1 WHERE name = N'row 3';
SELECT id FROM DUCK.capdb.dbo.t1 WHERE code = 'C4';
EXEC master.dbo.sp_serveroption N'DUCK', 'collation compatible', 'false';
