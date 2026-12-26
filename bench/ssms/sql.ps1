# The sample database, a linked server to itself (LOOP) and the capture, on the VM's own SQL Server
foreach ($file in 'sample.sql', 'linked.sql', 'capture.sql') { sqlcmd -E -S . -C -b -I -i "C:\bench\$file"; "$file $LASTEXITCODE" }
