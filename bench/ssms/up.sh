#!/bin/bash
# A Windows VM with SQL Server 2025 (Developer) for SSMS. Nothing can connect to it: it is driven by run-command.
# It costs about 0.4 EUR an hour and is switched off at 22:00 UTC; ssms/down.sh deletes all of it.
. "$(dirname "$0")/common.sh"
az group create -n "$RG" -l "$LOC" --tags purpose=tsql-ssms-bench -o none
az storage account create -g "$RG" -n "$STORAGE" -l "$LOC" --sku Standard_LRS --allow-blob-public-access false -o none
az storage container create --account-name "$STORAGE" --account-key "$(storage_key)" -n files -o none
az vm create -g "$RG" -n "$VM" -l "$LOC" --image MicrosoftSQLServer:sql2025-ws2025:stddev-gen2:latest \
  --size Standard_D4ds_v6 --admin-username "$WIN_USER" --admin-password "$WIN_PASSWORD" \
  --nsg-rule NONE --public-ip-sku Standard --os-disk-delete-option Delete --nic-delete-option Delete -o none
az vm auto-shutdown -g "$RG" -n "$VM" --time 2200 -o none
az vm show -g "$RG" -n "$VM" -d --query '{state:powerState,size:hardwareProfile.vmSize}' -o json
