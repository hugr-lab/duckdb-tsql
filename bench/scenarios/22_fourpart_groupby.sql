SELECT flag, COUNT(*) AS n, AVG(amount) AS a FROM DUCK.capdb.dbo.t1 GROUP BY flag HAVING COUNT(*) > 1;
SELECT DISTINCT flag FROM DUCK.capdb.dbo.t1;
SELECT TOP 5 * FROM DUCK.capdb.dbo.t1;
