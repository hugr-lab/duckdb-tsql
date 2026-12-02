#!/bin/bash
# Starts the ACI group again: certbot fetches a new certificate (Let's Encrypt allows 5 duplicate certificates a week),
# and the backend database is created again (the restart left the SQL Server empty).
. "$(dirname "$0")/common.sh"
az container start -g "$AZ_RG" -n tsql-eq -o none
backend_setup
