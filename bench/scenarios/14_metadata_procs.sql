EXEC sp_catalogs N'DUCK';
EXEC sp_tables_ex N'DUCK', @table_catalog = N'capdb';
EXEC sp_columns_ex N'DUCK', N't1', N'dbo', N'capdb';
EXEC sp_primarykeys N'DUCK', N't1', N'dbo', N'capdb';
EXEC sp_indexes N'DUCK', N't1', N'dbo', N'capdb';
EXEC sp_foreignkeys N'DUCK', N't1', N'dbo', N'capdb';
