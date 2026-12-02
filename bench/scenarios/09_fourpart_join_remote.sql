SELECT a.id, b.qty FROM DUCK.capdb.dbo.t1 a JOIN DUCK.capdb.dbo.t2 b ON b.t1_id = a.id WHERE b.qty > 50;
