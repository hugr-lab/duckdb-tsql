#!/bin/bash
# Deletes the whole resource group (ACI, the SQL server and the head database) and the local .env.azure.
. "$(dirname "$0")/common.sh"
az group delete -n "$AZ_RG" --yes --no-wait -o none && echo "deleting $AZ_RG"
rm -f .env.azure
