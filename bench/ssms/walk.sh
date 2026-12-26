#!/bin/bash
# SSMS on the VM expands Object Explorer; its screenshots, the log and what the scripts wrote come to logs-ssms/:
#   walk.sh [-Linked,DUCK|-Short|-Look] [the most nodes to expand] [seconds to wait]
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"
remote ssms/run.ps1 User="$WIN_USER" ${1:+Arguments="$1"} Most="${2:-900}"
sleep "${3:-90}" # when walk.log has no "end" in its last line, the walk still ran: wait longer
remote ssms/send.ps1 Url="$(files_url)"
mkdir -p logs-ssms
pull_file out.zip logs-ssms/out.zip
unzip -qo logs-ssms/out.zip -d logs-ssms && tail -n 1 logs-ssms/walk.log
