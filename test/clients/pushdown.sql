-- What SQL Server pushes for pushdown_queries.sql: written by linked_pushdown.py ... record
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004","Tbl1001"."code" "Col1005","Tbl1001"."amount" "Col1006","Tbl1001"."created" "Col1007","Tbl1001"."dt" "Col1008","Tbl1001"."flag" "Col1009","Tbl1001"."uid" "Col1010","Tbl1001"."data" "Col1011","Tbl1001"."f" "Col1012","Tbl1001"."d" "Col1013","Tbl1001"."big" "Col1014","Tbl1001"."tm" "Col1015","Tbl1001"."ti" "Col1016","Tbl1001"."mo" "Col1017","Tbl1001"."dto" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."name" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(nvarchar(max),"Tbl1001"."name",0)=N'row 5'
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."code"='C5'
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(nvarchar(max),"Tbl1001"."name",0) like N'row 1%' COLLATE Latin1_General_100_BIN2_UTF8
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."code" like '%5' COLLATE Latin1_General_100_BIN2_UTF8
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."code" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"=(3) OR "Tbl1001"."id"=(2) OR "Tbl1001"."id"=(1)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<>(3) AND "Tbl1001"."id"<>(2) AND "Tbl1001"."id"<>(1)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id">=(5) AND "Tbl1001"."id"<=(10) OR "Tbl1001"."amount" IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<=(5) AND "Tbl1001"."f"<>(2.0000000000000000e+000)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."amount">(10.5000) AND "Tbl1001"."f"<(1.5000000000000000e+000)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."d"=convert(date, '2024-05-01')
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."created">=convert(datetime2(7), '2024-05-01T10:00:00')
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."dt">=convert(datetime2(7), '2024-05-01T00:00:00')
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."tm">convert(time(7), '01:00:00')
SELECT "Tbl1001"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."dto">convert(datetimeoffset(7), '2024-05-01T00:00:00+02:00')
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."flag"=(1)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."uid"={guid'6F9619FF-8B86-D011-B42D-00C04FC964FF'}
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."data"=0x01
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."mo">(5.0000)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."big">(3000000000.)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"=(5)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"=5
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."code"='C5' OR 5 IS NULL
SELECT "Tbl1001"."id" "Col1007","Tbl1001"."amount" "Col1008","Tbl1001"."f" "Col1009","Tbl1001"."id"+(1) "Expr1002","Tbl1001"."amount"*(2.) "Expr1003","Tbl1001"."f"/(3.0000000000000000e+000) "Expr1004","Tbl1001"."id"%(3) "Expr1005", -"Tbl1001"."id" "Expr1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."amount" "Col1006","Tbl1001"."big" "Col1007","Tbl1001"."id"/(2) "Expr1002","Tbl1001"."big"/(7) "Expr1003","Tbl1001"."amount"/(3.) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"/(2)=(5)
SELECT "Tbl1001"."id" "Col1006","Tbl1001"."id"&(1) "Expr1002","Tbl1001"."id"|(2) "Expr1003","Tbl1001"."id"^(3) "Expr1004",~"Tbl1001"."id" "Expr1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ("Tbl1001"."id"&(1))=(1)
SELECT "Tbl1001"."name" "Col1003",CONVERT(nvarchar(max),"Tbl1001"."name",0)+N'x' "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE (CONVERT(nvarchar(max),"Tbl1001"."name",0)+N'x')=N'row 5x'
SELECT "Tbl1001"."id" "Col1003",CASE WHEN "Tbl1001"."id">(5) THEN (1) ELSE (0) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CASE WHEN "Tbl1001"."id">(5) THEN (1) ELSE (0) END=(1)
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."amount" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CASE WHEN ("Tbl1001"."amount" IS NOT NULL) THEN CONVERT(float(53),"Tbl1001"."amount",0) ELSE CASE WHEN ("Tbl1001"."f" IS NOT NULL) THEN "Tbl1001"."f" ELSE (0.0000000000000000e+000) END END>(5.0000000000000000e+000)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CASE WHEN "Tbl1001"."id"=(5) THEN NULL ELSE "Tbl1001"."id" END IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(10),"Tbl1001"."id",0)='5'
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(date,"Tbl1001"."created",0)=convert(date, '2024-05-01')
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(10),"Tbl1001"."created",120)='2024-05-01'
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."d" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."d">'2024-05-01'
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."name" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(nvarchar(max),upper("Tbl1001"."name"),0)=N'ROW 5' OR lower("Tbl1001"."code")='c5'
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."amount" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE abs("Tbl1001"."id")=(5) AND floor("Tbl1001"."f")=(2.0000000000000000e+000) AND ceiling("Tbl1001"."f")=(3.0000000000000000e+000)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE sqrt("Tbl1001"."f")>(5.0000000000000000e+000) AND CONVERT(int,power(CONVERT(float(53),"Tbl1001"."id",0),(2.0000000000000000e+000)),0)>(5) AND sign("Tbl1001"."id")=(1)
SELECT COUNT(*) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT COUNT(*) "Expr1002",COUNT("Tbl1001"."name") "Expr1003",COUNT(DISTINCT "Tbl1001"."code") "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT COUNT_BIG(*) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT SUM("Tbl1001"."amount") "Expr1002",AVG("Tbl1001"."amount") "Expr1003",MIN("Tbl1001"."id") "Expr1004",MAX("Tbl1001"."d") "Expr1005",SUM("Tbl1001"."id") "Expr1006",AVG("Tbl1001"."id") "Expr1007",SUM("Tbl1001"."f") "Expr1008",AVG("Tbl1001"."f") "Expr1009" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT STDEV("Tbl1001"."f") "Expr1002",VAR("Tbl1001"."f") "Expr1003",STDEVP("Tbl1001"."f") "Expr1004",VARP("Tbl1001"."f") "Expr1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."code" "Col1003",SUM("Tbl1001"."amount") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."code"
SELECT "Tbl1001"."flag" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1006" ASC
SELECT "Tbl1001"."id" "Col1004","Tbl1001"."flag" "Col1005","Tbl1001"."ti" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id">(5) ORDER BY "Col1005" ASC,"Col1006" ASC
SELECT "Tbl1001"."d" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."flag" "Col1009","Tbl1001"."ti" "Col1010" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1009" ASC,"Col1010" ASC
SELECT MIN("Tbl1001"."name") "Expr1002",MAX("Tbl1001"."code") "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."code" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."code" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."code"
SELECT "Tbl1001"."flag" "Col1006","Tbl1001"."ti" "Col1007" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1007" ASC,"Col1006" ASC
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."name" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1002" ASC
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."name" "Col1003","Tbl1001"."amount" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1004" DESC,"Col1002" ASC
SELECT "Tbl1001"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1003" ASC
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."ti" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1003" ASC
SELECT TOP (5) "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1002" ASC
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."code" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1003" ASC,"Col1002" ASC
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."d" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1003" DESC
SELECT "Tbl1000"."id" "Col1007","Tbl1001"."qty" "Col1006" FROM "tsql_pushdown"."main"."t2" "Tbl1001","tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id"="Tbl1001"."t1_id"
SELECT "Col1008","Tbl1001"."qty" "Col1007" FROM "tsql_pushdown"."main"."t2" "Tbl1001",(SELECT "Tbl1000"."id" "Col1008" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id"<(10)) Qry1009 WHERE "Col1008"="Tbl1001"."t1_id"
SELECT "Tbl1000"."id" "Col1007","Tbl1001"."qty" "Col1006" FROM "tsql_pushdown"."main"."t2" "Tbl1001" RIGHT OUTER JOIN "tsql_pushdown"."main"."t1" "Tbl1000" ON "Tbl1001"."t1_id"="Tbl1000"."id" AND "Tbl1001"."qty">(3)
SELECT "Tbl1000"."id" "Col1005","Tbl1001"."qty" "Col1007" FROM "tsql_pushdown"."main"."t1" "Tbl1000" RIGHT OUTER JOIN "tsql_pushdown"."main"."t2" "Tbl1001" ON "Tbl1001"."t1_id"="Tbl1000"."id"
SELECT "Tbl1000"."id" "Col1007","Tbl1001"."qty" "Col1006" FROM "tsql_pushdown"."main"."t2" "Tbl1001" FULL OUTER JOIN "tsql_pushdown"."main"."t1" "Tbl1000" ON "Tbl1001"."t1_id"="Tbl1000"."id"
SELECT "Tbl1000"."id" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id"<(3)
SELECT "Tbl1001"."id" "Col1003" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."id"<(3)
SELECT "Tbl1000"."flag" "Col1031","partialagg1003" FROM (SELECT "Tbl1001"."t1_id" "Col1027",SUM("Tbl1001"."qty") "partialagg1003" FROM "tsql_pushdown"."main"."t2" "Tbl1001" GROUP BY "Tbl1001"."t1_id") Qry1029,"tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id"="Col1027" ORDER BY "Col1031" ASC
SELECT "Tbl1000"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE EXISTS (SELECT "Tbl1001"."t1_id" "Col1004","Tbl1001"."qty" "Col1005" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."t1_id"="Tbl1000"."id" AND "Tbl1001"."qty"=(3))
SELECT "Tbl1000"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE NOT EXISTS (SELECT "Tbl1001"."t1_id" "Col1004" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."t1_id"="Tbl1000"."id")
SELECT "Tbl1000"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id" = ANY (SELECT "Col1004" FROM (SELECT "Tbl1002"."t1_id" "Col1004" FROM "tsql_pushdown"."main"."t2" "Tbl1002") "Any_Source_Tbl" )
SELECT "Tbl1000"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id" > ALL (SELECT "Col1005" FROM (SELECT "Tbl1002"."id" "Col1004","Tbl1002"."t1_id" "Col1005" FROM "tsql_pushdown"."main"."t2" "Tbl1002" WHERE "Tbl1002"."id"<(5)) "All_Source_Tbl" )
SELECT "Tbl1000"."id" "Col1005",(SELECT "Expr1003" FROM (SELECT "Expr1002","Expr1002" "Expr1003" FROM (SELECT MAX("Tbl1001"."qty") "Expr1002" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."t1_id"="Tbl1000"."id") Qry1008) "Subquery_Source_Tbl" ) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1000"
SELECT "Tbl1000"."id" "Col1021" FROM "tsql_pushdown"."main"."t1" "Tbl1000" ORDER BY "Col1021" ASC
SELECT "Tbl1001"."id" "Col1015","Tbl1001"."qty" "Col1017" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."t1_id"=5 ORDER BY "Col1015" ASC
SELECT "Tbl1000"."id" "Col1014" FROM "tsql_pushdown"."main"."t1" "Tbl1000" ORDER BY "Col1014" ASC
SELECT "Expr1002","Expr1002" "Expr1003" FROM (SELECT MAX("Tbl1001"."qty") "Expr1002" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."t1_id"=5) Qry1013
SELECT "Union1005" FROM (SELECT "Tbl1001"."id" "Union1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" UNION ALL SELECT "Tbl1003"."id" "Union1005" FROM "tsql_pushdown"."main"."t2" "Tbl1003") Qry1008
SELECT "Union1005" FROM (SELECT "Tbl1001"."id" "Union1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" UNION SELECT "Tbl1003"."t1_id" "Union1005" FROM "tsql_pushdown"."main"."t2" "Tbl1003") Qry1008
SELECT "Col1004" FROM (SELECT "Tbl1001"."id" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."id") Qry1005 WHERE EXISTS (SELECT "Tbl1003"."t1_id" "Col1006" FROM "tsql_pushdown"."main"."t2" "Tbl1003" WHERE "Col1004"="Tbl1003"."t1_id")
SELECT "Col1004" FROM (SELECT "Tbl1001"."id" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."id") Qry1005 WHERE NOT EXISTS (SELECT "Tbl1003"."t1_id" "Col1006" FROM "tsql_pushdown"."main"."t2" "Tbl1003" WHERE "Col1004"="Tbl1003"."t1_id")
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1004" ASC,"Col1003" ASC
SELECT "Tbl1001"."id" "Col1009","Tbl1001"."amount" "Col1010" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1009" ASC
SELECT "Col1003","Expr1002" FROM (SELECT "Tbl1001"."code" "Col1003",COUNT(*) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."code") Qry1004 WHERE "Expr1002">(5)
SELECT "Tbl1001"."name" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE 5="Tbl1001"."id"
SELECT "partialagg1003" FROM (SELECT "Tbl1001"."t1_id" "Col1009",SUM("Tbl1001"."qty") "partialagg1003" FROM "tsql_pushdown"."main"."t2" "Tbl1001" GROUP BY "Tbl1001"."t1_id") Qry1011 WHERE 5="Col1009"
SELECT "Tbl1002"."t1_id" "Col1017","Tbl1002"."qty" "Col1018" FROM "tsql_pushdown"."main"."t2" "Tbl1002" WHERE 5="Tbl1002"."t1_id"
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."name" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1000"."id" "Col1005" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id"=5
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CASE WHEN "Tbl1001"."flag"=(1) THEN "Tbl1001"."id" ELSE (0) END>(5)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(nvarchar(max),"Tbl1001"."name",0) IS DISTINCT FROM N'row 5'
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE eomonth("Tbl1001"."d")=convert(date, '2024-05-31')
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE abs("Tbl1001"."id") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE acos("Tbl1001"."f"/(9.9999000000000000e+004)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE asin("Tbl1001"."f"/(9.9999000000000000e+004)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE atan("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE atn2("Tbl1001"."f",(2.0000000000000000e+000)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ceiling("Tbl1001"."amount") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE cos("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE cot("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE degrees("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE exp("Tbl1001"."f"/(9.9990000000000000e+003)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE floor("Tbl1001"."amount") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE log("Tbl1001"."f",(2.7182818284590451e+000)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE log("Tbl1001"."f",(2.0000000000000000e+000)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE log10("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE (3.1415926535897931e+000)*CONVERT(float(53),"Tbl1001"."id",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE power("Tbl1001"."f",(2.0000000000000000e+000)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE radians("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."f" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE sign("Tbl1001"."id") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE sin("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE sqrt("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE tan("Tbl1001"."f") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"%(3) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ("Tbl1001"."id"&(1)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ("Tbl1001"."id"^(3)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ~"Tbl1001"."id" IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ( -"Tbl1001"."id") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ascii("Tbl1001"."code") IS NULL
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."ti" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE concat("Tbl1001"."code","Tbl1001"."name") IS NULL
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004","Tbl1001"."code" "Col1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE lower("Tbl1001"."code") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE upper("Tbl1001"."code") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ltrim("Tbl1001"."code") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE rtrim("Tbl1001"."code") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE reverse("Tbl1001"."code") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE soundex("Tbl1001"."code") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE space(CONVERT(int,"Tbl1001"."ti",0)) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE ("Tbl1001"."code"+'x') IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE (CONVERT(nvarchar(max),"Tbl1001"."name",0)+N'x') IS NULL
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."created" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."created" "Col1003","Tbl1001"."d" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE eomonth("Tbl1001"."d") IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE datefromparts((2024),(1),CONVERT(int,"Tbl1001"."ti",0)%(28)+(1)) IS NULL
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."dto" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(bigint,"Tbl1001"."id",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(10),"Tbl1001"."id",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(decimal(12,2),"Tbl1001"."id",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(int,"Tbl1001"."f",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(int,"Tbl1001"."amount",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(datetime2(7),"Tbl1001"."d",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(date,"Tbl1001"."created",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(time(7),"Tbl1001"."created",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(10),"Tbl1001"."d",112) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(30),"Tbl1001"."created",121) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(char(8),"Tbl1001"."d",3) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE TRY_CAST("Tbl1001"."code" AS int) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(36),"Tbl1001"."uid",0) IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CASE WHEN ("Tbl1001"."amount" IS NOT NULL) THEN "Tbl1001"."amount" ELSE (0.0000) END IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CASE WHEN "Tbl1001"."id">(5) THEN (1) ELSE (0) END IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CASE WHEN CONVERT(int,"Tbl1001"."ti",0)=(1) THEN (1) ELSE CASE WHEN CONVERT(int,"Tbl1001"."ti",0)=(2) THEN (2) ELSE CASE WHEN CONVERT(int,"Tbl1001"."ti",0)=(3) THEN (3) ELSE NULL END END END IS NULL
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CASE WHEN "Tbl1001"."ti"=(1) THEN (10) ELSE CASE WHEN "Tbl1001"."ti"=(2) THEN (20) ELSE NULL END END IS NULL
SELECT "Tbl1001"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE N'row 5'=CONVERT(nvarchar(max),"Tbl1001"."name",0)
SELECT "Tbl1001"."ti" "Col1003",COUNT(*) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",COUNT("Tbl1001"."amount") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",COUNT(DISTINCT "Tbl1001"."id") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1003",COUNT_BIG(*) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",COUNT_BIG("Tbl1001"."id") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",SUM("Tbl1001"."id") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",SUM("Tbl1001"."big") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",SUM("Tbl1001"."amount") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",SUM("Tbl1001"."f") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",SUM(DISTINCT "Tbl1001"."id") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1003",SUM("Tbl1001"."mo") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",AVG("Tbl1001"."id") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",AVG("Tbl1001"."amount") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",AVG("Tbl1001"."f") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",AVG(DISTINCT "Tbl1001"."id") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",MIN("Tbl1001"."d") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",MAX("Tbl1001"."created") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",MIN("Tbl1001"."code") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",MAX("Tbl1001"."name") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",STDEV("Tbl1001"."f") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",STDEVP("Tbl1001"."f") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",VAR("Tbl1001"."f") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",VARP("Tbl1001"."f") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",STDEV("Tbl1001"."amount") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",CHECKSUM_AGG("Tbl1001"."id") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."code" "Col1003","Tbl1001"."ti" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1004" ASC
SELECT "Tbl1001"."ti" "Col1004",SUM(CASE WHEN "Tbl1001"."id">(5) THEN (1) ELSE (0) END) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1004",SUM("Tbl1001"."id"*(2)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."ti" "Col1005",SUM(CONVERT(float(53),"Tbl1001"."amount",0)*"Tbl1001"."f") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Col1006","Expr1002","Expr1003","Expr1002"-"Expr1003" "Expr1004" FROM (SELECT "Tbl1001"."ti" "Col1006",MAX("Tbl1001"."id") "Expr1002",MIN("Tbl1001"."id") "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti") Qry1007
SELECT "Tbl1001"."ti" "Col1004",SUM(CONVERT(bigint,"Tbl1001"."id",0)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT "Tbl1001"."d" "Col1009","Tbl1001"."ti" "Col1010" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1010" ASC
SELECT "Tbl1001"."code" "Col1006","Tbl1001"."ti" "Col1007" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1007" ASC
SELECT "Tbl1001"."f" "Col1006","Tbl1001"."ti" "Col1007" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1007" ASC
SELECT "Tbl1001"."flag" "Col1009","Tbl1001"."ti" "Col1010" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1010" ASC,"Col1009" ASC
SELECT "Col1003","Expr1002" FROM (SELECT "Tbl1001"."ti" "Col1003",COUNT(*) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti") Qry1004 WHERE "Expr1002">(5)
SELECT "Col1006","Expr1003" FROM (SELECT "Tbl1001"."ti" "Col1006",SUM("Tbl1001"."amount") "Expr1002",COUNT(*) "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."d">convert(date, '2024-05-01') GROUP BY "Tbl1001"."ti") Qry1007 WHERE "Expr1002">(5.0000) ORDER BY "Col1006" ASC
SELECT "Col1003","Expr1002" FROM (SELECT "Tbl1001"."ti" "Col1003",COUNT(*) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti") Qry1004 ORDER BY "Expr1002" DESC
SELECT "Col1003","Expr1002" FROM (SELECT "Tbl1001"."ti" "Col1003",COUNT(*) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti") Qry1004 ORDER BY "Expr1002" DESC,"Col1003" ASC
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."id" "Col1004","Tbl1001"."id"%(10) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1005 GROUP BY "Expr1002"
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."created" "Col1004",CONVERT(date,"Tbl1001"."created",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1005 GROUP BY "Expr1002"
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."id" "Col1004",CASE WHEN "Tbl1001"."id">(5) THEN (1) ELSE (0) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1005 GROUP BY "Expr1002"
SELECT "Col1029","Col1030",CONVERT(int,"Expr1003",0) "Expr1002","Expr1003" FROM (SELECT "Tbl1001"."flag" "Col1029","Tbl1001"."ti" "Col1030",COUNT(*) "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY GROUPING SETS((),("Tbl1001"."flag"),("Tbl1001"."ti"),("Tbl1001"."flag","Tbl1001"."ti"))) Qry1031
SELECT "Col1015","Col1016",CONVERT(int,"Expr1003",0) "Expr1002","Expr1003" FROM (SELECT "Tbl1001"."flag" "Col1015","Tbl1001"."ti" "Col1016",COUNT(*) "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY GROUPING SETS(("Tbl1001"."flag"),("Tbl1001"."ti"))) Qry1017
SELECT "Tbl1001"."ti" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti"
SELECT COUNT(DISTINCT "Tbl1001"."ti") "Expr1002",COUNT(DISTINCT "Tbl1001"."flag") "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004","Tbl1001"."code" "Col1005","Tbl1001"."amount" "Col1006","Tbl1001"."created" "Col1007","Tbl1001"."dt" "Col1008","Tbl1001"."flag" "Col1009","Tbl1001"."uid" "Col1010","Tbl1001"."data" "Col1011","Tbl1001"."f" "Col1012","Tbl1001"."d" "Col1013","Tbl1001"."big" "Col1014","Tbl1001"."tm" "Col1015","Tbl1001"."ti" "Col1016","Tbl1001"."mo" "Col1017","Tbl1001"."dto" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1003" ASC
SELECT TOP (5) "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."ti"=(3)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."ti"=(3) ORDER BY "Col1002" ASC
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."code" "Col1003","Tbl1001"."amount" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."ti"=(3) ORDER BY "Col1004" DESC,"Col1003" ASC
SELECT "Col1003","Expr1002" FROM (SELECT "Tbl1001"."id" "Col1003","Tbl1001"."id"+(1) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1004 ORDER BY "Expr1002" ASC
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."ti" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1004" ASC,"Col1003" ASC
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."ti" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1006" ASC
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."amount" "Col1004","Tbl1001"."ti" "Col1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1005" ASC
SELECT "Tbl1001"."id" "Col1007","Tbl1001"."amount" "Col1008" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1007" ASC
SELECT "Tbl1001"."id" "Col1013" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1013" ASC
SELECT "Tbl1001"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."ti" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."ti"=(3) AND "Tbl1001"."id">(5)
SELECT "Col1016","Expr1005" FROM (SELECT "Tbl1004"."ti" "Col1013",SUM("Tbl1004"."amount") "Expr1005" FROM "tsql_pushdown"."main"."t1" "Tbl1004" GROUP BY "Tbl1004"."ti") Qry1014,(SELECT "Tbl1001"."ti" "Col1016" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti") Qry1017 WHERE "Col1013"="Col1016"
SELECT COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."ti" "Col1005",SUM("Tbl1001"."amount") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti") Qry1006 WHERE "Expr1002">(5.0000)
SELECT "Tbl1001"."id" "Col1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"=(1)
SELECT "Tbl1002"."id" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1002" WHERE "Tbl1002"."id"=(5+(1))
SELECT "Col1011","Col1009" FROM (SELECT "Tbl1001"."t1_id" "Col1008","Tbl1001"."qty" "Col1009" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."qty"=(3)) Qry1010,(SELECT "Tbl1000"."id" "Col1011","Tbl1000"."ti" "Col1012" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."ti"=(5)) Qry1013 WHERE "Col1011"="Col1008"
SELECT "Tbl1000"."id" "Col1007","Tbl1001"."qty" "Col1006" FROM "tsql_pushdown"."main"."t2" "Tbl1001" RIGHT OUTER JOIN "tsql_pushdown"."main"."t1" "Tbl1000" ON "Tbl1001"."t1_id"="Tbl1000"."id"
SELECT "Tbl1000"."id" "Col1005","Tbl1001"."qty" "Col1004" FROM "tsql_pushdown"."main"."t2" "Tbl1001" RIGHT OUTER JOIN "tsql_pushdown"."main"."t1" "Tbl1000" ON "Tbl1001"."t1_id"="Tbl1000"."id" WHERE "Tbl1001"."id" IS NULL
SELECT "Tbl1000"."id" "Col1005","Tbl1001"."qty" "Col1004" FROM "tsql_pushdown"."main"."t2" "Tbl1001","tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id"=("Tbl1001"."qty"+(1))
SELECT "Tbl1000"."id" "Col1007","Tbl1001"."qty" "Col1006" FROM "tsql_pushdown"."main"."t2" "Tbl1001","tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1001"."t1_id">"Tbl1000"."id" AND "Tbl1001"."t1_id"<("Tbl1000"."id"+(3))
SELECT "Col1013","Col1012","Tbl1002"."code" "Col1010" FROM "tsql_pushdown"."main"."t1" "Tbl1002",(SELECT "Tbl1000"."id" "Col1013","Tbl1001"."t1_id" "Col1011","Tbl1001"."qty" "Col1012" FROM "tsql_pushdown"."main"."t2" "Tbl1001","tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1001"."t1_id"="Tbl1000"."id") Qry1014 WHERE "Col1012"="Tbl1002"."id"
SELECT "Tbl1000"."id" "Col1014","Col1012","Col1010" FROM (SELECT "Tbl1001"."t1_id" "Col1011","Tbl1001"."qty" "Col1012","Tbl1002"."id" "Col1009","Tbl1002"."code" "Col1010" FROM "tsql_pushdown"."main"."t1" "Tbl1002","tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."qty"="Tbl1002"."id") Qry1013 RIGHT OUTER JOIN "tsql_pushdown"."main"."t1" "Tbl1000" ON "Col1011"="Tbl1000"."id"
SELECT "Tbl1000"."id" "Col1008","Tbl1001"."id" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001","tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."code"="Tbl1001"."code"
SELECT "Tbl1000"."id" "Col1002","Tbl1001"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1000","tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1000"."id"="Tbl1001"."t1_id"
SELECT "Tbl1000"."ti" "Col1006",SUM("Tbl1001"."qty") "Expr1002" FROM "tsql_pushdown"."main"."t2" "Tbl1001","tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id"="Tbl1001"."t1_id" GROUP BY "Tbl1000"."ti"
SELECT "Tbl1000"."ti" "Col1007",COUNT(*) "Expr1002",MAX("Tbl1001"."qty") "Expr1003" FROM "tsql_pushdown"."main"."t2" "Tbl1001" RIGHT OUTER JOIN "tsql_pushdown"."main"."t1" "Tbl1000" ON "Tbl1001"."t1_id"="Tbl1000"."id" GROUP BY "Tbl1000"."ti"
SELECT "Tbl1000"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE EXISTS (SELECT "Tbl1001"."t1_id" "Col1004" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."t1_id"="Tbl1000"."id")
SELECT "Tbl1000"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."id" <> ALL (SELECT "Col1004" FROM (SELECT "Tbl1002"."t1_id" "Col1004" FROM "tsql_pushdown"."main"."t2" "Tbl1002") "All_Source_Tbl" )
SELECT "Tbl1000"."id" "Col1005" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."amount">(SELECT "Expr1004" FROM (SELECT "Expr1003","Expr1003" "Expr1004" FROM (SELECT AVG("Tbl1002"."amount") "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1002") Qry1008) "Subquery_Source_Tbl" )
SELECT "Tbl1000"."id" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1000"."amount">(SELECT "Expr1003" FROM (SELECT "Expr1002","Expr1002" "Expr1003" FROM (SELECT AVG("Tbl1001"."qty") "Expr1002" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."t1_id"="Tbl1000"."id") Qry1008) "Subquery_Source_Tbl" )
SELECT "Tbl1000"."id" "Col1007","Tbl1001"."qty" "Col1006" FROM "tsql_pushdown"."main"."t2" "Tbl1001","tsql_pushdown"."main"."t1" "Tbl1000" WHERE "Tbl1001"."t1_id"="Tbl1000"."id"
SELECT "Tbl1000"."id" "Col1010","Expr1002" FROM (SELECT "Tbl1001"."t1_id" "Col1007","Tbl1001"."qty" "Col1008","Tbl1001"."qty" "Expr1002" FROM "tsql_pushdown"."main"."t2" "Tbl1001") Qry1009 RIGHT OUTER JOIN "tsql_pushdown"."main"."t1" "Tbl1000" ON "Col1007"="Tbl1000"."id"
SELECT "Tbl1001"."id" "Col1015","Tbl1001"."qty" "Col1017" FROM "tsql_pushdown"."main"."t2" "Tbl1001" WHERE "Tbl1001"."t1_id"=5 ORDER BY "Col1015" DESC
SELECT "Tbl1000"."id" "Col1010","Expr1002" FROM (SELECT "Tbl1001"."t1_id" "Col1007",SUM("Tbl1001"."qty") "Expr1002" FROM "tsql_pushdown"."main"."t2" "Tbl1001" GROUP BY "Tbl1001"."t1_id") Qry1009 RIGHT OUTER JOIN "tsql_pushdown"."main"."t1" "Tbl1000" ON "Col1007"="Tbl1000"."id"
SELECT "Tbl1000"."id" "Col1003","Tbl1000"."ti" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1000"
SELECT "Tbl1001"."amount" "Col1015","Tbl1001"."flag" "Col1016","Tbl1001"."ti" "Col1017" FROM "tsql_pushdown"."main"."t1" "Tbl1001" ORDER BY "Col1017" ASC
SELECT "Tbl1001"."id" "Col1008","Tbl1001"."amount" "Col1009","Tbl1001"."f" "Col1010",CONVERT(float(53),"Tbl1001"."amount",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Union1006" FROM (SELECT CONVERT(int,"Tbl1001"."ti",0) "Union1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" UNION SELECT "Tbl1004"."qty" "Union1006" FROM "tsql_pushdown"."main"."t2" "Tbl1004") Qry1009
SELECT "Union1007",COUNT(*) "Expr1006" FROM (SELECT CONVERT(int,"Tbl1001"."ti",0) "Union1007" FROM "tsql_pushdown"."main"."t1" "Tbl1001" UNION ALL SELECT "Tbl1004"."qty" "Union1007" FROM "tsql_pushdown"."main"."t2" "Tbl1004") Qry1010 GROUP BY "Union1007"
SELECT "Expr1002" FROM (SELECT "Expr1002" FROM (SELECT "Tbl1001"."ti" "Col1005",CONVERT(int,"Tbl1001"."ti",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1006 GROUP BY "Expr1002") Qry1007 WHERE NOT EXISTS (SELECT "Tbl1004"."qty" "Col1008" FROM "tsql_pushdown"."main"."t2" "Tbl1004" WHERE "Expr1002"="Tbl1004"."qty")
SELECT "Expr1002" FROM (SELECT "Expr1002" FROM (SELECT "Tbl1001"."ti" "Col1005",CONVERT(int,"Tbl1001"."ti",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1006 GROUP BY "Expr1002") Qry1007 WHERE EXISTS (SELECT "Tbl1004"."qty" "Col1008" FROM "tsql_pushdown"."main"."t2" "Tbl1004" WHERE "Expr1002"="Tbl1004"."qty")
SELECT "Tbl1001"."name" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"=5
SELECT "partialagg1003","partialagg1005" FROM (SELECT "Tbl1001"."ti" "Col1017",COUNT_BIG("Tbl1001"."amount") "partialagg1003",SUM("Tbl1001"."amount") "partialagg1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti") Qry1018 WHERE 5="Col1017"
SELECT "partialagg1008" FROM (SELECT "Tbl1001"."ti" "Col1048",SUM("Tbl1002"."qty") "partialagg1008" FROM "tsql_pushdown"."main"."t1" "Tbl1001","tsql_pushdown"."main"."t2" "Tbl1002" WHERE "Tbl1001"."id"="Tbl1002"."t1_id" GROUP BY "Tbl1001"."ti") Qry1051 WHERE "Col1048"=5
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."name" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."ti"=5 ORDER BY "Col1002" ASC
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(nvarchar(max),"Tbl1001"."name",0) like N'%_5[0-9]%' COLLATE Latin1_General_100_BIN2_UTF8
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE NOT CONVERT(nvarchar(max),"Tbl1001"."name",0) like N'row%' COLLATE Latin1_General_100_BIN2_UTF8
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(nvarchar(max),"Tbl1001"."name",0)>N'row 5' AND CONVERT(nvarchar(max),"Tbl1001"."name",0)<=N'row 7'
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."amount"=(4.5000) OR "Tbl1001"."amount"=(3.0000) OR "Tbl1001"."amount"=(1.5000) OR "Tbl1001"."f"=(2.0000000000000000e+000) OR "Tbl1001"."f"=(1.0000000000000000e+000)
SELECT "Tbl1001"."id" "Col1006",N'const' "Expr1002",NULL "Expr1003",(1.5) "Expr1004",convert(date, '2024-01-01') "Expr1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(3)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WITH (NOLOCK) WHERE "Tbl1001"."id"=(5)
SELECT "Tbl1001"."id" "Col1003",'q' "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",N'q' "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",CASE WHEN "Tbl1001"."id">(3) THEN 'many' ELSE 'x' END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."id" "Col1003",CASE WHEN "Tbl1001"."id">(3) THEN N'many' ELSE N'x' END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."id" "Col1004",CASE WHEN "Tbl1001"."id">(3) THEN 'many' ELSE NULL END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1005 GROUP BY "Expr1002"
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004",CASE WHEN "Tbl1001"."id">(3) THEN "Tbl1001"."code" ELSE CONVERT(varchar(max),'x',0) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",CASE WHEN "Tbl1001"."id">(3) THEN "Tbl1001"."name" ELSE CONVERT(varchar(max),'x',0) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",CASE WHEN "Tbl1001"."id">(3) THEN CONVERT(varchar(20),"Tbl1001"."name",0) ELSE 'x' END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",CASE WHEN "Tbl1001"."id">(3) THEN CONVERT(nvarchar(max),"Tbl1001"."name",0) ELSE CONVERT(nvarchar(max),N'x',0) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004",CASE WHEN ("Tbl1001"."code" IS NOT NULL) THEN "Tbl1001"."code" ELSE CONVERT(varchar(max),'none',0) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",CASE WHEN ("Tbl1001"."name" IS NOT NULL) THEN CONVERT(nvarchar(max),"Tbl1001"."name",0) ELSE CONVERT(nvarchar(max),N'none',0) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004",CASE WHEN "Tbl1001"."code"='C1' THEN NULL ELSE "Tbl1001"."code" END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",upper(CONVERT(varchar(20),"Tbl1001"."name",0)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",upper(CONVERT(nvarchar(20),"Tbl1001"."name",0)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",upper("Tbl1001"."name") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",upper(CONVERT(nvarchar(max),"Tbl1001"."name",0)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",reverse(CONVERT(varchar(12),"Tbl1001"."id",0)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",ltrim(CONVERT(varchar(12),"Tbl1001"."id",0))+'x' "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004",CONVERT(varchar(12),"Tbl1001"."id",0)+'-'+"Tbl1001"."code" "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",CONVERT(varchar(12),"Tbl1001"."id",0)+'-'+"Tbl1001"."name" "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."created" "Col1004",CONVERT(varchar(10),"Tbl1001"."created",120) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1005 GROUP BY "Expr1002"
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."name" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT MAX(CONVERT(varchar(20),"Tbl1001"."name",0)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT MAX(upper("Tbl1001"."code")) "Expr1002",MIN(CONVERT(nvarchar(max),"Tbl1001"."name",0)+N'x') "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT MAX(CONVERT(nvarchar(max),"Tbl1001"."name",0)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."ti" "Col1004",space(CONVERT(int,"Tbl1001"."ti",0)) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Union1007" FROM (SELECT 'a' "Union1007" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(3) UNION ALL SELECT 'bcd' "Union1007" FROM "tsql_pushdown"."main"."t2" "Tbl1004" WHERE "Tbl1004"."id"<(3)) Qry1010
SELECT "Union1006" FROM (SELECT "Tbl1001"."code" "Union1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(3) UNION SELECT CONVERT(varchar(max),'bcd',0) "Union1006" FROM "tsql_pushdown"."main"."t2" "Tbl1003" WHERE "Tbl1003"."id"<(3)) Qry1010
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."ti" "Col1004",CASE WHEN "Tbl1001"."ti"<(9) THEN 'low' ELSE 'high' END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1005 GROUP BY "Expr1002"
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",CONVERT(nvarchar(max),"Tbl1001"."name",0)+N'x' "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004","Tbl1001"."code"+'x' "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",CONVERT(char(10),"Tbl1001"."name",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."name" "Col1004",CONVERT(nchar(10),"Tbl1001"."name",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."data" "Col1004","Tbl1001"."data"+0x01 "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",0x01 "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",CONVERT(varbinary(8),"Tbl1001"."id",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."data" "Col1004",CASE WHEN "Tbl1001"."id">(3) THEN "Tbl1001"."data" ELSE CONVERT(varbinary(max),0x01,0) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT MAX("Tbl1001"."data") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."data" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",CASE WHEN "Tbl1001"."id">(3) THEN NULL ELSE 'x' END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."id" "Col1003",(1) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",(1.5) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1003",CONVERT(numeric(10,0),"Tbl1001"."id",0)*(1.5) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(5)
SELECT "Tbl1001"."id" "Col1007","Tbl1001"."amount" "Col1008","Tbl1001"."id"/(2) "Expr1002",CONVERT(numeric(10,0),"Tbl1001"."id",0)/(2.0) "Expr1003","Tbl1001"."amount"/(3.) "Expr1004","Tbl1001"."amount"*"Tbl1001"."amount" "Expr1005","Tbl1001"."amount"/"Tbl1001"."amount" "Expr1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Expr1002","Expr1003","Expr1004","Expr1005","Expr1006","Expr1002"/(3.) "Expr1007","Expr1002"/CONVERT(numeric(10,0),"Expr1003",0) "Expr1008" FROM (SELECT SUM("Tbl1001"."amount") "Expr1002",COUNT(*) "Expr1003",AVG("Tbl1001"."amount") "Expr1004",AVG("Tbl1001"."id") "Expr1005",AVG("Tbl1001"."ti") "Expr1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1012
SELECT "Col1006","Expr1002","Expr1003","Expr1002"/"Expr1003" "Expr1004" FROM (SELECT "Tbl1001"."ti" "Col1006",SUM("Tbl1001"."id") "Expr1002",COUNT(*) "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" GROUP BY "Tbl1001"."ti") Qry1007
SELECT "Col1006","Expr1002","Col1006"/(3.) "Expr1003","Col1006"*(2.) "Expr1004" FROM (SELECT "Tbl1001"."mo" "Col1006",SUM("Tbl1001"."mo") "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9) GROUP BY "Tbl1001"."mo") Qry1007
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."amount" "Col1006","Tbl1001"."big" "Col1007","Tbl1001"."id"%(3) "Expr1002","Tbl1001"."amount"%(3.) "Expr1003","Tbl1001"."big"%(7) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."id" "Col1003",CASE WHEN "Tbl1001"."id">(3) THEN (1.0) ELSE (2.5) END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Expr1002",MAX("Col1008") "Expr1003",MIN("Col1009") "Expr1004",MAX("Col1006") "Expr1005" FROM (SELECT "Tbl1001"."created" "Col1007","Tbl1001"."dt" "Col1008","Tbl1001"."tm" "Col1009","Tbl1001"."dto" "Col1006",CONVERT(date,"Tbl1001"."created",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001") Qry1010 GROUP BY "Expr1002"
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."created" "Col1004","Tbl1001"."dt" "Col1005","Tbl1001"."flag" "Col1006",CASE WHEN "Tbl1001"."flag"=(1) THEN "Tbl1001"."created" ELSE "Tbl1001"."dt" END "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(9)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."created">convert(datetime2(7), '2025-01-01T00:00:00') AND "Tbl1001"."dt"<convert(datetime2(7), '2025-06-01T00:00:00')
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."d"=convert(date, '2024-01-05') AND ("Tbl1001"."code"='C3' OR "Tbl1001"."code"='C2' OR "Tbl1001"."code"='C1')
SELECT "Tbl1001"."id" "Col1004","Tbl1001"."amount" "Col1005",CONVERT(real(24),"Tbl1001"."amount",0) "Expr1002",TRY_CAST("Tbl1001"."id" AS real(24)) "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(datetimeoffset(3),"Tbl1001"."created",0)=convert(datetimeoffset(7), '2024-05-01T02:00:00+02:00')
SELECT "Tbl1001"."id" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(datetime2(3),"Tbl1001"."dto",0)<convert(datetime2(7), '2026-01-01T00:00:05')
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."code" "Col1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(60)
SELECT "Tbl1001"."id" "Col1004","Tbl1001"."code" "Col1005",TRY_CAST("Tbl1001"."code" AS datetime2(3)) "Expr1002",convert(date, '2024-02-29') "Expr1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE TRY_CAST("Tbl1001"."code" AS datetime2(3)) IS NULL AND "Tbl1001"."id"<(60)
SELECT "Tbl1001"."id" "Col1006","Tbl1001"."amount" "Col1007","Tbl1001"."f" "Col1008",CONVERT(int,"Tbl1001"."amount",0) "Expr1002",CONVERT(int,"Tbl1001"."f",0) "Expr1003",CONVERT(bigint, -"Tbl1001"."amount",0) "Expr1004",CONVERT(smallint, -"Tbl1001"."f",0) "Expr1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(int,"Tbl1001"."amount",0)=(12)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(bigint,"Tbl1001"."f",0)=(7)
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."id" "Col1004","Tbl1001"."f" "Col1005",CONVERT(int,"Tbl1001"."f",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(100)) Qry1006 GROUP BY "Expr1002"
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."id" "Col1004","Tbl1001"."amount" "Col1005",CONVERT(smallint,"Tbl1001"."amount",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(100)) Qry1006 GROUP BY "Expr1002"
SELECT "Tbl1001"."id" "Col1006","Tbl1001"."flag" "Col1007","Tbl1001"."big" "Col1008","Tbl1001"."ti" "Col1009","Tbl1001"."mo" "Col1010",CONVERT(int,"Tbl1001"."mo",0) "Expr1002",CONVERT(decimal(20,0),"Tbl1001"."big",0) "Expr1003",CONVERT(int,"Tbl1001"."flag",0) "Expr1004",CONVERT(bigint,"Tbl1001"."ti",0) "Expr1005" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."code" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(60)
SELECT "Tbl1001"."code" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1007","Tbl1001"."code" "Col1008" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(60)
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."data" "Col1006",CONVERT(int,"Tbl1001"."data",0) "Expr1002",CONVERT(bigint,"Tbl1001"."data",0) "Expr1003",CONVERT(tinyint,"Tbl1001"."data",0) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id">=(250) AND "Tbl1001"."id"<=(270)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(int,"Tbl1001"."data",0)=(300)
SELECT "Tbl1001"."id" "Col1003","Tbl1001"."amount" "Col1004",CONVERT(int,CONVERT(money,"Tbl1001"."amount",0),0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1007","Tbl1001"."f" "Col1008",CONVERT(varchar(30),"Tbl1001"."f",0) "Expr1002",CONVERT(varchar(30),"Tbl1001"."f",1) "Expr1003",CONVERT(varchar(30),"Tbl1001"."f"*(1.0000000000000000e+006),2) "Expr1004",CONVERT(varchar(30),"Tbl1001"."f"/(3.0000000000000000e+000),3) "Expr1005",CONVERT(nvarchar(30),"Tbl1001"."f"/(3.0000000000000000e+000),0) "Expr1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."f" "Col1006",CONVERT(varchar(30),CONVERT(real(24),"Tbl1001"."f",0)/(3.0000000000000000e+000),0) "Expr1002",CONVERT(varchar(30),"Tbl1001"."f"*(1.0000000000000000e+006),0) "Expr1003",CONVERT(varchar(30),"Tbl1001"."f"/(1.0000000000000000e+005),0) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(30),"Tbl1001"."f",0)='3'
SELECT "Expr1002",COUNT(*) "Expr1003" FROM (SELECT "Tbl1001"."id" "Col1004","Tbl1001"."f" "Col1005",CONVERT(varchar(30),"Tbl1001"."f",0) "Expr1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(100)) Qry1006 GROUP BY "Expr1002"
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."amount" "Col1006",CONVERT(varchar(30),CONVERT(money,"Tbl1001"."amount",0),0) "Expr1002",CONVERT(varchar(30),CONVERT(money,"Tbl1001"."amount"*(1000.),0),1) "Expr1003",CONVERT(varchar(30),CONVERT(money, -"Tbl1001"."amount",0),2) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(30),CONVERT(money,"Tbl1001"."amount",0),0)='1.50'
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."uid" "Col1006",CONVERT(varchar(36),"Tbl1001"."uid",0) "Expr1002",CONVERT(nvarchar(40),"Tbl1001"."uid",0) "Expr1003",CONVERT(char(36),"Tbl1001"."uid",0) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1002","Tbl1001"."uid" "Col1003" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."uid" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001"
SELECT "Tbl1001"."id" "Col1008","Tbl1001"."amount" "Col1009","Tbl1001"."created" "Col1010","Tbl1001"."flag" "Col1011","Tbl1001"."d" "Col1012","Tbl1001"."big" "Col1013",CONVERT(varchar(40),"Tbl1001"."created",121) "Expr1002",CONVERT(varchar(40),"Tbl1001"."d",121) "Expr1003",CONVERT(varchar(10),"Tbl1001"."created",121) "Expr1004",CONVERT(varchar(40),"Tbl1001"."amount",0) "Expr1005",CONVERT(varchar(40),"Tbl1001"."big",0) "Expr1006",CONVERT(varchar(5),"Tbl1001"."flag",0) "Expr1007" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(varchar(40),"Tbl1001"."created",121)='2024-01-05 00:00:00.000'
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."amount" "Col1006","Tbl1001"."uid" "Col1007","Tbl1001"."f" "Col1008",TRY_CAST("Tbl1001"."f" AS varchar(2)) "Expr1002",TRY_CAST("Tbl1001"."uid" AS varchar(35)) "Expr1003",TRY_CAST(CONVERT(money,"Tbl1001"."amount",0) AS varchar(4)) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1006","Tbl1001"."created" "Col1007" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."created" "Col1006" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1006","Tbl1001"."created" "Col1007" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(100)
SELECT "Tbl1001"."id" "Col1005","Tbl1001"."created" "Col1006",CONVERT(datetime,"Tbl1001"."id",0) "Expr1002",CONVERT(smalldatetime,"Tbl1001"."id",0) "Expr1003",CONVERT(datetime,CONVERT(time(7),"Tbl1001"."created",0),0) "Expr1004" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE "Tbl1001"."id"<(40)
SELECT "Tbl1001"."id" "Col1002" FROM "tsql_pushdown"."main"."t1" "Tbl1001" WHERE CONVERT(datetime,"Tbl1001"."id",0)<convert(datetime, '1900-01-10T00:00:00')
