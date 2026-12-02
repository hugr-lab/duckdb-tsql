#!/bin/bash
# Stops the ACI group (no compute billed while stopped; the free-offer database pauses itself).
. "$(dirname "$0")/common.sh"
az container stop -g "$AZ_RG" -n tsql-eq -o none && echo "stopped"
