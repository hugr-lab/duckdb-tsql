-- four-part reads, connection closed while idle between them
SELECT COUNT(*) AS n FROM DUCK.capdb.dbo.t1 WHERE id <= 5;
WAITFOR DELAY '00:00:06';
SELECT COUNT(*) AS n FROM DUCK.capdb.dbo.t1 WHERE id <= 7;
