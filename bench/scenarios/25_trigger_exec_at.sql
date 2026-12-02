EXEC master.dbo.sp_serveroption N'DUCK', 'remote proc transaction promotion', 'false';
IF OBJECT_ID('dbo.src5') IS NOT NULL DROP TABLE dbo.src5;
CREATE TABLE dbo.src5 (id int PRIMARY KEY, v nvarchar(20));
GO
CREATE TRIGGER dbo.trg_src5 ON dbo.src5 AFTER INSERT AS
BEGIN
    DECLARE @sql nvarchar(max) = N'INSERT INTO capdb.dbo.t1 (id, name) VALUES '
        + (SELECT STRING_AGG(CONCAT(N'(', id + 2000, N', N''', REPLACE(v, N'''', N''''''), N''')'), N', ') FROM inserted);
    EXEC (@sql) AT DUCK;
END
GO
INSERT INTO dbo.src5 VALUES (1, N'a'), (2, N'b');
SELECT COUNT(*) AS n_remote FROM DUCK.capdb.dbo.t1 WHERE id > 2000;
BEGIN TRAN; INSERT INTO dbo.src5 VALUES (3, N'c'); ROLLBACK;
SELECT COUNT(*) AS n_after_rollback FROM DUCK.capdb.dbo.t1 WHERE id > 2000;
DELETE FROM DUCK.capdb.dbo.t1 WHERE id > 1000;
EXEC master.dbo.sp_serveroption N'DUCK', 'remote proc transaction promotion', 'true';
