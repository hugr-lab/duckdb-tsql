SELECT id FROM DUCK.capdb.dbo.t1
WHERE created >= '2026-01-05' AND name LIKE N'row 1%' AND id IN (11, 12, 13, 14)
  AND amount BETWEEN 1 AND 100 AND d < DATEADD(day, 30, '2026-01-01') AND flag = 1 AND uid IS NOT NULL;
