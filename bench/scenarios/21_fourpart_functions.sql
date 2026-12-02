SELECT id FROM DUCK.capdb.dbo.t1
WHERE LOWER(code) = 'c4' OR UPPER(name) = N'ROW 5' OR LEN(note) = 6 OR ISNULL(f, 0) > 6
   OR YEAR(created) = 2027 OR CAST(big AS varchar(20)) = '7000000000' OR SUBSTRING(name, 1, 3) = N'zzz';
