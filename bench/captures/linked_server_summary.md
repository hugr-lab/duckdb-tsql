# MSOLEDBSQL linked server: what the remote server is asked

Source: `logs/capture.jsonl`, 468 request/response pairs.

## RPC sp_reset_connection
- seen 75× in: 01_testlinkedserver, 02_openquery_const, 03_openquery_table, 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 13_exec_at, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `sp_reset_connection()` flags=0
- other tokens: DONEPROC, RETURNSTATUS

## BATCH select collationname(0x0904D00034)
- seen 4× in: 02_openquery_const, 15_insert, 19_collation_compatible, 20_fourpart_predicates
- result set 1: ` nvarchar(256)`
    - ["SQL_Latin1_General_CP1_CI_AS"]
- other tokens: DONE

## RPC sp_prepare
- seen 2× in: 02_openquery_const, 03_openquery_table
- call: `sp_prepare(? intN[4] OUT='0', ? ntext='None', ? ntext="SELECT 1 AS a, N'x' AS b, CAST(1.5 AS decimal(10,2)) AS c", ? intN[4]='1')` flags=0
- return values:  intN[4]=1
- result set 1: `a int NOT NULL` | `b nvarchar(2) NOT NULL` | `c decimal(10,2)`
- other tokens: DONEINPROC, DONEPROC, RETURNSTATUS, RETURNVALUE

## RPC sp_unprepare
- seen 21× in: 02_openquery_const, 03_openquery_table, 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `sp_unprepare(? intN[4]='1')` flags=0
- other tokens: DONEPROC, RETURNSTATUS

## BATCH SET XACT_ABORT OFF
- seen 48× in: 02_openquery_const, 03_openquery_table, 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- other tokens: DONE

## TRANS_MGR TM_BEGIN_XACT
- seen 48× in: 02_openquery_const, 03_openquery_table, 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- payload: `{"request": 5, "rest": "0200"}`
- other tokens: DONE, ENVCHANGE, SESSIONSTATE

## BATCH SELECT 1 AS a, N'x' AS b, CAST(1.5 AS decimal(10,2)) AS c
- seen 1× in: 02_openquery_const
- result set 1: `a int NOT NULL` | `b nvarchar(2) NOT NULL` | `c decimal(10,2)`
    - [1, "x", "1.50"]
- other tokens: DONE

## TRANS_MGR TM_ROLLBACK_XACT
- seen 45× in: 02_openquery_const, 03_openquery_table, 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- payload: `{"request": 8, "rest": "0000"}`
- other tokens: DONE, ENVCHANGE, SESSIONSTATE

## BATCH SELECT id, name, amount, created FROM capdb.dbo.t1 WHERE id < 5
- seen 1× in: 03_openquery_table
- result set 1: `id int NOT NULL` | `name nvarchar(100)` | `amount decimal(18,4)` | `created datetime2(3)`
    - [1, "row 1", "1.5000", "2026-01-02 00:00:00"]
    - [2, "row 2", "3.0000", "2026-01-03 00:00:00"]
    - [3, "row 3", "4.5000", "2026-01-04 00:00:00"]
- other tokens: DONE

## RPC [<db>].[sys].sp_tables_info_90_rowset_64
- seen 23× in: 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `[capdb].[sys].sp_tables_info_90_rowset_64(? nvarchar(4)='t1', ? nvarchar(6)='dbo', ? nvarchar(2)='None')` flags=0
- result set 1: `TABLE_CATALOG nvarchar(256)` | `TABLE_SCHEMA nvarchar(256)` | `TABLE_NAME nvarchar(256) NOT NULL` | `TABLE_TYPE nvarchar(60)` | `TABLE_GUID uniqueidentifier[16]` | `BOOKMARKS bitN[1]` | `BOOKMARK_TYPE intN[4]` | `BOOKMARK_DATATYPE intN[2]` | `BOOKMARK_MAXIMUM_LENGTH intN[4]` | `BOOKMARK_INFORMATION intN[4]` | `TABLE_VERSION intN[8]` | `CARDINALITY intN[4]` | `DESCRIPTION nvarchar(2)` | `TABLE_PROPID intN[4]` | `TABLE_FLAGS intN[4]`
    - ["capdb", "dbo", "t1", "TABLE", null, true, 1, 21, 8, 0, 198968673934662, 20, null, null, 0]
- other tokens: DONEINPROC, DONEPROC, ORDER, RETURNSTATUS

## RPC [<db>].[sys].sp_columns_100_rowset
- seen 24× in: 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 14_metadata_procs, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `[capdb].[sys].sp_columns_100_rowset(? nvarchar(4)='t1', ? nvarchar(6)='dbo', ? nvarchar(2)='None')` flags=0
- result set 1: `TABLE_CATALOG nvarchar(256)` | `TABLE_SCHEMA nvarchar(256)` | `TABLE_NAME nvarchar(256) NOT NULL` | `COLUMN_NAME nvarchar(256)` | `COLUMN_GUID uniqueidentifier[16]` | `COLUMN_PROPID intN[4]` | `ORDINAL_POSITION intN[4]` | `COLUMN_HASDEFAULT bitN[1]` | `COLUMN_DEFAULT nvarchar(4000)` | `COLUMN_FLAGS intN[4]` | `IS_NULLABLE bitN[1]` | `DATA_TYPE smallint NOT NULL` | `TYPE_GUID uniqueidentifier[16]` | `CHARACTER_MAXIMUM_LENGTH intN[4]` | `CHARACTER_OCTET_LENGTH intN[4]` | `NUMERIC_PRECISION intN[2]` | `NUMERIC_SCALE intN[2]` | `DATETIME_PRECISION intN[4]` | `CHARACTER_SET_CATALOG nvarchar(256)` | `CHARACTER_SET_SCHEMA nvarchar(256)` | `CHARACTER_SET_NAME nvarchar(256)` | `COLLATION_CATALOG nvarchar(256)` | `COLLATION_SCHEMA nvarchar(256)` | `COLLATION_NAME nvarchar(256)` | `DOMAIN_CATALOG nvarchar(256)` | `DOMAIN_SCHEMA nvarchar(256)` | `DOMAIN_NAME nvarchar(256)` | `DESCRIPTION nvarchar(2)` | `COLUMN_LCID intN[4]` | `COLUMN_COMPFLAGS intN[4]` | `COLUMN_SORTID intN[4]` | `COLUMN_TDSCOLLATION binary(5)` | `IS_COMPUTED bitN[1]` | `SS_XML_SCHEMACOLLECTION_CATALOGNAME nvarchar(256)` | `SS_XML_SCHEMACOLLECTION_SCHEMANAME nvarchar(256)` | `SS_XML_SCHEMACOLLECTIONNAME nvarchar(256)` | `SS_UDT_CATALOGNAME nvarchar(256)` | `SS_UDT_SCHEMANAME nvarchar(256)` | `SS_UDT_NAME nvarchar(256)` | `SS_UDT_ASSEMBLY_TYPENAME nvarchar(8000)` | `SS_IS_SPARSE bitN[1]` | `SS_IS_COLUMN_SET bitN[1]`
    - ["capdb", "dbo", "t1", "id", null, null, 1, false, null, 20, false, 3, null, null, null, 10, null, null, null, null, null, null, null, null, null, null, null, null, null, null, 52, null, false, null, null, null, null, null, null, null, false, false]
    - ["capdb", "dbo", "t1", "name", null, null, 2, false, null, 100, true, 130, null, 50, 100, null, null, null, "master", "dbo", "iso_1", "master", "dbo", "SQL_Latin1_General_CP1_CI_AS", null, null, null, null, 1033, 196609, 52, "0x0904d00034", false, null, null, null, null, null, null, null, false, false]
    - ["capdb", "dbo", "t1", "code", null, null, 3, false, null, 100, true, 129, null, 10, 10, null, null, null, "master", "dbo", "iso_1", "master", "dbo", "Latin1_General_100_BIN2", null, null, null, null, 1033, 4194304, 52, "0x0904002200", false, null, null, null, null, null, null, null, false, false]
- other tokens: DONEINPROC, DONEPROC, ORDER, RETURNSTATUS

## RPC [<db>].[sys].sp_indexes_100_rowset
- seen 24× in: 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 14_metadata_procs, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `[capdb].[sys].sp_indexes_100_rowset(? nvarchar(4)='t1', ? nvarchar(2)='None', ? nvarchar(6)='dbo')` flags=0
- result set 1: `TABLE_CATALOG nvarchar(256)` | `TABLE_SCHEMA nvarchar(256)` | `TABLE_NAME nvarchar(256) NOT NULL` | `INDEX_CATALOG nvarchar(256)` | `INDEX_SCHEMA nvarchar(256)` | `INDEX_NAME nvarchar(256)` | `PRIMARY_KEY bitN[1]` | `UNIQUE bitN[1]` | `CLUSTERED bitN[1]` | `TYPE intN[2]` | `FILL_FACTOR intN[4]` | `INITIAL_SIZE intN[4]` | `NULLS intN[4]` | `SORT_BOOKMARKS bitN[1]` | `AUTO_UPDATE bitN[1]` | `NULL_COLLATION intN[4]` | `ORDINAL_POSITION intN[4]` | `COLUMN_NAME nvarchar(256)` | `COLUMN_GUID uniqueidentifier[16]` | `COLUMN_PROPID intN[4]` | `COLLATION intN[2]` | `CARDINALITY intN[4]` | `PAGES intN[4]` | `FILTER_CONDITION nvarchar(max)` | `INTEGRATED bitN[1]` | `STATUS intN[4]`
    - ["capdb", "dbo", "t1", "capdb", "dbo", "ix_t1_name", false, false, false, 1, 0, null, null, false, true, 4, 1, "name", null, null, 1, null, 1, null, false, 0]
    - ["capdb", "dbo", "t1", "capdb", "dbo", "PK__t1__3213E83F94ADCEBC", true, true, true, 1, 0, null, null, false, true, 4, 1, "id", null, null, 1, 20, 1, null, true, 0]
- other tokens: DONEINPROC, DONEPROC, ORDER, RETURNSTATUS

## RPC [<db>].[sys].sp_check_constbytable_rowset
- seen 23× in: 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `[capdb].[sys].sp_check_constbytable_rowset(? nvarchar(4)='t1', ? nvarchar(6)='dbo', ? nvarchar(2)='None', ? nvarchar(2)='None')` flags=0
- result set 1: `TABLE_CATALOG nvarchar(256)` | `TABLE_SCHEMA nvarchar(256)` | `TABLE_NAME nvarchar(256) NOT NULL` | `CONSTRAINT_CATALOG nvarchar(256)` | `CONSTRAINT_SCHEMA nvarchar(256)` | `CONSTRAINT_NAME nvarchar(256) NOT NULL` | `CHECK_CLAUSE nvarchar(8000)` | `DESCRIPTION nvarchar(2)`
- other tokens: DONEINPROC, DONEPROC, ORDER, RETURNSTATUS

## RPC [<db>].[sys].sp_table_statistics2_rowset
- seen 26× in: 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `[capdb].[sys].sp_table_statistics2_rowset(? nvarchar(4)='t1', ? nvarchar(6)='dbo', ? nvarchar(10)='capdb', ? nvarchar(2)='None', ? nvarchar(2)='None', ? nvarchar(2)='None')` flags=0
- result set 1: `TABLE_CATALOG nvarchar(256)` | `TABLE_SCHEMA nvarchar(256)` | `TABLE_NAME nvarchar(256)` | `STATISTICS_CATALOG nvarchar(256)` | `STATISTICS_SCHEMA nvarchar(256)` | `STATISTICS_NAME nvarchar(256)` | `STATISTICS_TYPE intN[2]` | `COLUMN_NAME nvarchar(256)` | `COLUMN_GUID uniqueidentifier[16]` | `COLUMN_PROPID intN[4]` | `ORDINAL_POSITION intN[4]` | `SAMPLE_PCT intN[2]` | `LAST_UPDATE_TIME datetimeN[8]` | `NO_OF_RANGES intN[4]` | `COLUMN_CARDINALITY intN[8]` | `TUPLE_CARDINALITY intN[8]` | `TABLE_CARDINALITY intN[8]` | `AVG_COLUMN_LENGTH floatN[4]`
- result set 2: `TABLE_CATALOG nvarchar(256)` | `TABLE_SCHEMA nvarchar(256)` | `TABLE_NAME nvarchar(256)` | `STATISTICS_CATALOG nvarchar(256)` | `STATISTICS_SCHEMA nvarchar(256)` | `STATISTICS_NAME nvarchar(256)` | `STATISTICS_TYPE intN[2]` | `COLUMN_NAME nvarchar(256)` | `COLUMN_GUID uniqueidentifier[16]` | `COLUMN_PROPID intN[4]` | `ORDINAL_POSITION intN[4]` | `SAMPLE_PCT intN[2]` | `LAST_UPDATE_TIME datetimeN[8]` | `NO_OF_RANGES intN[4]` | `COLUMN_CARDINALITY intN[8]` | `TUPLE_CARDINALITY intN[8]` | `TABLE_CARDINALITY intN[8]` | `AVG_COLUMN_LENGTH floatN[4]`
    - ["capdb", "dbo", "t1", "capdb", "dbo", "PK__t1__3213E83F94ADCEBC", 5, "id", null, null, 1, 100, "2026-11-02 17:34:27.223333", 11, null, 20, 20, 4.0]
- other tokens: DONEINPROC, DONEPROC, INFO, RETURNSTATUS

## RPC [<db>].sp_getschemalock
- seen 21× in: 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `[sys].sp_getschemalock(? intN[4] OUT='None', ? intN[8] OUT='None', ? nvarchar(36)='"capdb"."dbo"."t1"')` flags=0
- return values:  intN[4]=1;  intN[8]=198968673934662
- other tokens: DONEPROC, RETURNSTATUS, RETURNVALUE

## RPC sp_prepexec
- seen 19× in: 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `sp_prepexec(? intN[4] OUT='0', ? ntext='None', ? ntext='SELECT "Tbl1002"."id" "Col1005","Tbl1002"."name" "Col1006","')` flags=0
- return values:  intN[4]=3
- result set 1: `Col1005 int NOT NULL` | `Col1006 nvarchar(100)` | `Col1007 varchar(10)` | `Col1008 decimal(18,4)` | `Col1009 datetime2(3)` | `Col1010 bitN[1]` | `Col1011 uniqueidentifier[16]` | `Col1012 varbinary(16)` | `Col1013 floatN[8]` | `Col1014 date` | `Col1015 intN[8]` | `Col1003 nvarchar(max)`
    - [1, "row 1", "C1", "1.5000", "2026-01-02 00:00:00", true, "9642cd59-3533-43fd-b3cf-1eee9beea969", "0x0000000000000001", 0.333333, "2026-01-02", 1000000000, "x"]
    - [2, "row 2", "C2", "3.0000", "2026-01-03 00:00:00", false, "04532b62-f581-4e34-a373-126224461fc8", "0x0000000000000002", 0.666666, "2026-01-03", 2000000000, "xx"]
    - [3, "row 3", "C3", "4.5000", "2026-01-04 00:00:00", true, "460f00c4-5010-4544-8cbc-e23a388c2433", "0x0000000000000003", 1.0, "2026-01-04", 3000000000, "xxx"]
- other tokens: DONEINPROC, DONEPROC, RETURNSTATUS, RETURNVALUE

## RPC [<db>].sp_releaseschemalock
- seen 21× in: 04_fourpart_all, 05_fourpart_int_filter, 06_fourpart_string_filter, 07_fourpart_agg, 08_fourpart_top_order, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 12_fourpart_view, 15_insert, 16_update, 17_delete, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions, 22_fourpart_groupby
- call: `[sys].sp_releaseschemalock(? intN[4]='1')` flags=0
- other tokens: DONEPROC, RETURNSTATUS

## BATCH DBCC SHOW_STATISTICS(N'"capdb"."dbo"."t1"',<stat>) WITH HISTOGRAM_STEPS
- seen 10× in: 05_fourpart_int_filter, 09_fourpart_join_remote, 10_fourpart_join_local, 11_fourpart_param, 18_select_into_temp, 19_collation_compatible, 20_fourpart_predicates, 21_fourpart_functions
- result set 1: `RANGE_HI_KEY int NOT NULL` | `RANGE_ROWS floatN[4]` | `EQ_ROWS floatN[4]` | `DISTINCT_RANGE_ROWS intN[8]` | `AVG_RANGE_ROWS floatN[4]`
    - [1, 0.05000000074505806, 0.05000000074505806, 1, 1.0]
    - [3, 0.10000000149011612, 0.05000000074505806, 2, 1.0]
    - [5, 0.10000000149011612, 0.05000000074505806, 2, 1.0]
- other tokens: DONE, INFO

## BATCH SELECT 42 AS answer
- seen 1× in: 13_exec_at
- result set 1: `answer int NOT NULL`
    - [42]
- other tokens: DONE

## RPC [<db>].sp_catalogs_rowset2
- seen 1× in: 14_metadata_procs
- call: `[sys].sp_catalogs_rowset2()` flags=0
- result set 1: `CATALOG_NAME nvarchar(256) NOT NULL` | `DESCRIPTION nvarchar(2)`
    - ["capdb", null]
    - ["localdb", null]
    - ["master", null]
- other tokens: DONEINPROC, DONEPROC, ORDER, RETURNSTATUS

## LOGIN7
- seen 8× in: 14_metadata_procs, 15_insert, 19_collation_compatible, 20_fourpart_predicates
- other tokens: DONE, ENVCHANGE, FEATUREEXTACK, INFO, LOGINACK

## BATCH SELECT @@SPID
- seen 8× in: 14_metadata_procs, 15_insert, 19_collation_compatible, 20_fourpart_predicates
- result set 1: ` smallint NOT NULL`
    - [69]
- other tokens: DONE

## RPC [<db>].[sys].sp_tables_rowset2
- seen 1× in: 14_metadata_procs
- call: `[capdb].[sys].sp_tables_rowset2(? nvarchar(2)='None', ? nvarchar(2)='None')` flags=0
- result set 1: `TABLE_CATALOG nvarchar(256)` | `TABLE_SCHEMA nvarchar(256)` | `TABLE_NAME nvarchar(256) NOT NULL` | `TABLE_TYPE nvarchar(60)` | `TABLE_GUID uniqueidentifier[16]` | `DESCRIPTION nvarchar(2)` | `TABLE_PROPID intN[4]` | `DATE_CREATED datetime NOT NULL` | `DATE_MODIFIED datetimeN[8]`
    - ["capdb", "sys", "sysallocunits", "SYSTEM TABLE", null, null, null, "2009-04-13 12:59:11.076667", null]
    - ["capdb", "sys", "sysasymkeys", "SYSTEM TABLE", null, null, null, "2009-04-13 12:59:13.030000", null]
    - ["capdb", "sys", "sysaudacts", "SYSTEM TABLE", null, null, null, "2026-07-22 01:10:09.243333", null]
- other tokens: DONEINPROC, DONEPROC, ORDER, RETURNSTATUS

## RPC [<db>].sp_provider_types_100_rowset
- seen 1× in: 14_metadata_procs
- call: `[sys].sp_provider_types_100_rowset(? intN[2]='None', ? intN[1]='None')` flags=0
- result set 1: `TYPE_NAME nvarchar(256) NOT NULL` | `DATA_TYPE smallint NOT NULL` | `COLUMN_SIZE intN[4]` | `LITERAL_PREFIX nvarchar(64)` | `LITERAL_SUFFIX nvarchar(64)` | `CREATE_PARAMS nvarchar(64)` | `IS_NULLABLE bitN[1]` | `CASE_SENSITIVE bitN[1]` | `SEARCHABLE int NOT NULL` | `UNSIGNED_ATTRIBUTE intN[1]` | `FIXED_PREC_SCALE bit NOT NULL` | `AUTO_UNIQUE_VALUE tinyint NOT NULL` | `LOCAL_TYPE_NAME nvarchar(256) NOT NULL` | `MINIMUM_SCALE intN[2]` | `MAXIMUM_SCALE intN[2]` | `GUID uniqueidentifier[16]` | `TYPELIB nvarchar(2)` | `VERSION nvarchar(2)` | `IS_LONG bit NOT NULL` | `BEST_MATCH bitN[1]` | `IS_FIXEDLENGTH bitN[1]`
    - ["smallint", 2, 5, null, null, null, true, false, 3, 0, true, 1, "smallint", null, null, null, null, null, false, true, true]
    - ["int", 3, 10, null, null, null, true, false, 3, 0, true, 1, "int", null, null, null, null, null, false, true, true]
    - ["real", 4, 7, null, null, null, true, false, 3, 0, false, 0, "real", null, null, null, null, null, false, true, true]
- other tokens: DONEINPROC, DONEPROC, ORDER, RETURNSTATUS

## RPC [<db>].[sys].sp_primary_keys_rowset
- seen 1× in: 14_metadata_procs
- call: `[capdb].[sys].sp_primary_keys_rowset(? nvarchar(4)='t1', ? nvarchar(6)='dbo')` flags=0
- result set 1: `TABLE_CATALOG nvarchar(256)` | `TABLE_SCHEMA nvarchar(256)` | `TABLE_NAME nvarchar(256) NOT NULL` | `COLUMN_NAME nvarchar(256)` | `COLUMN_GUID uniqueidentifier[16]` | `COLUMN_PROPID intN[4]` | `ORDINAL intN[4]` | `PK_NAME nvarchar(256) NOT NULL`
    - ["capdb", "dbo", "t1", "id", null, null, 1, "PK__t1__3213E83F94ADCEBC"]
- other tokens: DONEINPROC, DONEPROC, ORDER, RETURNSTATUS

## RPC sp_cursoropen
- seen 1× in: 15_insert
- call: `sp_cursoropen(? intN[4] OUT='None', ? nvarchar(64)='select * from "capdb"."dbo"."t1"', ? intN[4] OUT='229378', ? intN[4] OUT='294916', ? intN[4] OUT='None')` flags=0
- return values:  intN[4]=180150007;  intN[4]=2;  intN[4]=4;  intN[4]=-1
- result set 1: `id int NOT NULL` | `name nvarchar(100)` | `code varchar(10)` | `amount decimal(18,4)` | `created datetime2(3)` | `flag bitN[1]` | `uid uniqueidentifier[16]` | `data varbinary(16)` | `f floatN[8]` | `d date` | `big intN[8]` | `note nvarchar(max)` | `ROWSTAT int NOT NULL`
- other tokens: COLINFO, DONEINPROC, DONEPROC, RETURNSTATUS, RETURNVALUE, TABNAME

## RPC sp_cursor
- seen 1× in: 15_insert
- call: `sp_cursor(? intN[4]='180150007', ? intN[4]='4', ? intN[4]='0', ? nvarchar(36)='[capdb].[dbo].[t1]', @id intN[4]='100', @name nvarchar(100)='inserted', @amount decimal(18,4)='1.2500')` flags=0
- other tokens: DONEINPROC, DONEPROC, RETURNSTATUS

## RPC sp_cursorclose
- seen 1× in: 15_insert
- call: `sp_cursorclose(? intN[4]='180150007')` flags=0
- other tokens: DONEPROC, RETURNSTATUS

## TRANS_MGR TM_COMMIT_XACT
- seen 3× in: 15_insert, 16_update, 17_delete
- payload: `{"request": 7, "rest": "0000"}`
- other tokens: DONE, ENVCHANGE, SESSIONSTATE

## BATCH DBCC SHOW_STATISTICS(N'"capdb"."dbo"."t1"',"_WA_Sys_00000003_48CFD27E") WITH HISTOGRAM_STEPS
- seen 1× in: 21_fourpart_functions
- result set 1: `RANGE_HI_KEY varchar(10)` | `RANGE_ROWS floatN[4]` | `EQ_ROWS floatN[4]` | `DISTINCT_RANGE_ROWS intN[8]` | `AVG_RANGE_ROWS floatN[4]`
    - ["C1", 0.05000000074505806, 0.05000000074505806, 1, 1.0]
    - ["C11", 0.10000000149011612, 0.05000000074505806, 2, 1.0]
    - ["C13", 0.10000000149011612, 0.05000000074505806, 2, 1.0]
- other tokens: DONE, INFO

## BATCH DBCC SHOW_STATISTICS(N'"capdb"."dbo"."t1"',"_WA_Sys_00000005_48CFD27E") WITH HISTOGRAM_STEPS
- seen 1× in: 21_fourpart_functions
- result set 1: `RANGE_HI_KEY datetime2(3)` | `RANGE_ROWS floatN[4]` | `EQ_ROWS floatN[4]` | `DISTINCT_RANGE_ROWS intN[8]` | `AVG_RANGE_ROWS floatN[4]`
    - ["2026-01-02 00:00:00", 0.05000000074505806, 0.05000000074505806, 1, 1.0]
    - ["2026-01-04 00:00:00", 0.10000000149011612, 0.05000000074505806, 2, 1.0]
    - ["2026-01-06 00:00:00", 0.10000000149011612, 0.05000000074505806, 2, 1.0]
- other tokens: DONE, INFO

## BATCH DBCC SHOW_STATISTICS(N'"capdb"."dbo"."t1"',"_WA_Sys_00000004_48CFD27E") WITH HISTOGRAM_STEPS
- seen 1× in: 22_fourpart_groupby
- result set 1: `RANGE_HI_KEY decimal(18,4)` | `RANGE_ROWS floatN[4]` | `EQ_ROWS floatN[4]` | `DISTINCT_RANGE_ROWS intN[8]` | `AVG_RANGE_ROWS floatN[4]`
    - ["1.5000", 0.05000000074505806, 0.05000000074505806, 1, 1.0]
    - ["4.5000", 0.10000000149011612, 0.05000000074505806, 2, 1.0]
    - ["7.5000", 0.10000000149011612, 0.05000000074505806, 2, 1.0]
- other tokens: DONE, INFO

## BATCH DBCC SHOW_STATISTICS(N'"capdb"."dbo"."t1"',"_WA_Sys_00000006_48CFD27E") WITH HISTOGRAM_STEPS
- seen 2× in: 22_fourpart_groupby
- result set 1: `RANGE_HI_KEY bitN[1]` | `RANGE_ROWS floatN[4]` | `EQ_ROWS floatN[4]` | `DISTINCT_RANGE_ROWS intN[8]` | `AVG_RANGE_ROWS floatN[4]`
    - [false, 0.5, 0.5, 1, 1.0]
    - [true, 0.5, 0.5, 1, 1.0]
- other tokens: DONE, INFO
