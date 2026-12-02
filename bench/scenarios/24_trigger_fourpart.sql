IF OBJECT_ID('dbo.src4') IS NOT NULL DROP TABLE dbo.src4;
CREATE TABLE dbo.src4 (id int PRIMARY KEY, v nvarchar(20));
GO
CREATE TRIGGER dbo.trg_src4 ON dbo.src4 AFTER INSERT AS
    INSERT INTO DUCK.capdb.dbo.t1 (id, name) SELECT id + 1000, v FROM inserted;
GO
INSERT INTO dbo.src4 VALUES (1, N'a'), (2, N'b');
SELECT COUNT(*) AS n_remote FROM DUCK.capdb.dbo.t1 WHERE id > 1000;
