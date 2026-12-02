-- run with the proxy's kill trigger touched during the WAITFOR (see run_kill.sh)
SELECT a FROM OPENQUERY(DUCK, 'SELECT 1 AS a');
WAITFOR DELAY '00:00:06';
SELECT a FROM OPENQUERY(DUCK, 'SELECT 2 AS a');
SELECT a FROM OPENQUERY(DUCK, 'SELECT 3 AS a');
