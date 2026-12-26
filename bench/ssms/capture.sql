-- Everything SSMS and a linked server send, with its time
IF EXISTS (SELECT 1 FROM sys.server_event_sessions WHERE name = 'ssms') DROP EVENT SESSION ssms ON SERVER;
CREATE EVENT SESSION ssms ON SERVER
ADD EVENT sqlserver.sql_batch_completed (SET collect_batch_text = 1
  ACTION (sqlserver.session_id, sqlserver.client_app_name, sqlserver.database_name)
  WHERE sqlserver.like_i_sql_unicode_string(sqlserver.client_app_name, N'Microsoft SQL Server%')),
ADD EVENT sqlserver.rpc_completed (SET collect_statement = 1
  ACTION (sqlserver.session_id, sqlserver.client_app_name, sqlserver.database_name)
  WHERE sqlserver.like_i_sql_unicode_string(sqlserver.client_app_name, N'Microsoft SQL Server%')),
ADD EVENT sqlserver.error_reported (ACTION (sqlserver.session_id, sqlserver.client_app_name, sqlserver.sql_text)
  WHERE severity > 10 AND sqlserver.like_i_sql_unicode_string(sqlserver.client_app_name, N'Microsoft SQL Server%'))
ADD TARGET package0.event_file (SET filename = N'C:\bench\out\ssms.xel', max_file_size = 200)
WITH (MAX_DISPATCH_LATENCY = 1 SECONDS, EVENT_RETENTION_MODE = ALLOW_SINGLE_EVENT_LOSS, MAX_MEMORY = 32 MB);
ALTER EVENT SESSION ssms ON SERVER STATE = START;
