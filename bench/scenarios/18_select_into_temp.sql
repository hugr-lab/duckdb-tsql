SELECT * INTO #tmp FROM DUCK.capdb.dbo.t1 WHERE id <= 3;
SELECT COUNT(*) FROM #tmp;
