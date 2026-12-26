#!/bin/bash
# After up.sh: SSMS and a desktop for it, and the files of sql.ps1
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"
remote ssms/install.ps1
push_files ssms/walk.ps1 ssms/sample.sql ssms/capture.sql ssms/linked.sql
remote ssms/desktop.ps1 User="$WIN_USER" Password="$WIN_PASSWORD"
remote ssms/fetch.ps1 Url="$(files_url)" Names=walk.ps1,sample.sql,capture.sql,linked.sql
az vm restart -g "$RG" -n "$VM"
