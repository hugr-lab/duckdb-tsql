-- the same inside an explicit local transaction: the remote connection is enlisted
SET XACT_ABORT OFF;
BEGIN TRAN;
SELECT COUNT(*) AS n FROM DUCK.capdb.dbo.t1 WHERE id <= 5;
WAITFOR DELAY '00:00:06';
SELECT COUNT(*) AS n FROM DUCK.capdb.dbo.t1 WHERE id <= 7;
SELECT @@TRANCOUNT AS trancount;
IF @@TRANCOUNT > 0 COMMIT;
