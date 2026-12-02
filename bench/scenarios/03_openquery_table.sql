SELECT * FROM OPENQUERY(DUCK, 'SELECT id, name, amount, created FROM capdb.dbo.t1 WHERE id < 5');
