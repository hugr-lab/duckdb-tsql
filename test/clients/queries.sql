-- One statement a line, on one connection, by every client. What it prints must be what it prints for SQL Server
CREATE TABLE #o (i int)
INSERT INTO #o VALUES (2), (NULL), (1)
SELECT i FROM #o ORDER BY i
SELECT i FROM #o ORDER BY i DESC
SELECT TOP 2 i FROM #o ORDER BY i
SELECT i, ROW_NUMBER() OVER (ORDER BY i) n FROM #o ORDER BY n
SELECT i, LAG(i) OVER (ORDER BY i DESC) n FROM #o ORDER BY i
SELECT i FROM #o UNION ALL SELECT 5 ORDER BY i
SELECT ISNULL(i, 0) x, CASE WHEN i IS NULL THEN N'нет' ELSE N'есть' END y FROM #o ORDER BY x
UPDATE #o SET i = 3 WHERE i = 2
DELETE FROM #o WHERE i IS NULL
SELECT CAST(SUM(i) AS int) x, MIN(i) y, MAX(i) z FROM #o
CREATE TABLE #t (id int, a bigint, b tinyint, c bit, d decimal(10,2), e float, f real, g nvarchar(20))
INSERT INTO #t VALUES (1, 9000000000, 200, 1, 1.50, 0.1, 2.5, N'Привет')
INSERT INTO #t VALUES (2, NULL, NULL, NULL, NULL, NULL, NULL, NULL)
INSERT INTO #t VALUES (3, -1, 0, 0, -99999999.99, 1e300, -1, N'')
SELECT * FROM #t ORDER BY id
CREATE TABLE #d (id int, a date, b datetime2(6), c time(6), d uniqueidentifier, e varbinary(10))
INSERT INTO #d VALUES (1, '2026-01-02', '2026-01-02 03:04:05.123456', '03:04:05', '6f9619ff-8b86-d011-b42d-00c04fc964ff', 0x00FF)
INSERT INTO #d VALUES (2, '0001-01-01', '9999-12-31 23:59:59.999999', '00:00:00', NULL, 0x)
SELECT * FROM #d ORDER BY id
CREATE TABLE #v (id int, v sql_variant)
INSERT INTO #v VALUES (1, CAST(5 AS int)), (2, NULL)
INSERT INTO #v VALUES (3, CAST(1.50 AS decimal(5,2)))
INSERT INTO #v VALUES (4, CAST('2026-01-02' AS date))
INSERT INTO #v VALUES (5, N'Привет')
SELECT id, v FROM #v ORDER BY id
SELECT REPLICATE(CAST(N'ж' AS nvarchar(max)), 20000) x
SELECT 1 x SELECT N'два' y
SELECT * FROM nosuch
SELECT nosuch FROM #o
SELECT 1 / 0 x
SELECT 1 FROM
SELECT 1 alive
