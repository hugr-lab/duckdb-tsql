INSERT INTO DUCK.capdb.dbo.t1 (id, name, amount) SELECT 200 + id, label, id FROM dbo.l1;
SELECT COUNT(*) AS n FROM DUCK.capdb.dbo.t1 WHERE id > 200;
DELETE FROM DUCK.capdb.dbo.t1 WHERE id > 200;
