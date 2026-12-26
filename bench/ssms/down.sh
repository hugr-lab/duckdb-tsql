#!/bin/bash
# Deletes the resource group with everything in it, and the secrets.
. "$(dirname "$0")/common.sh"
az group delete -n "$RG" --yes --no-wait -o none && echo "deleting $RG"
rm -f .env.ssms
