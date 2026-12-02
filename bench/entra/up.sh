#!/bin/bash
# Entra bench, step 1: the resource app (the door's audience: api://<appId>, v2 tokens, app role "automation") and a
# service principal for SQL Server (client secret, role assigned). Writes bench/.env.entra (chmod 600).
# Needs `az login` with rights to create app registrations and assign app roles in the tenant.
set -euo pipefail
cd "$(dirname "$0")/.."
umask 077
[ -f .env.entra ] && { echo ".env.entra exists - run entra/down.sh first"; exit 1; }
TENANT=$(az account show --query tenantId -o tsv)
ROLE_ID=$(uuidgen | tr 'A-Z' 'a-z')
ROLES=$(mktemp)
trap 'rm -f "$ROLES"' EXIT
cat > "$ROLES" <<JSON
[{"allowedMemberTypes": ["Application"], "description": "automation through a SQL Server linked server",
  "displayName": "automation", "isEnabled": true, "value": "automation", "id": "$ROLE_ID"}]
JSON
DOOR_APP=$(az ad app create --display-name "${DOOR_NAME:-tsql-bench-door}" --sign-in-audience AzureADMyOrg \
  --app-roles @"$ROLES" --query appId -o tsv)
az ad app update --id "$DOOR_APP" --identifier-uris "api://$DOOR_APP"
DOOR_OBJ=$(az ad app show --id "$DOOR_APP" --query id -o tsv)
az rest --method PATCH --url "https://graph.microsoft.com/v1.0/applications/$DOOR_OBJ" \
  --headers 'Content-Type=application/json' --body '{"api":{"requestedAccessTokenVersion":2}}'
DOOR_SP=$(az ad sp create --id "$DOOR_APP" --query id -o tsv)
AGENT_APP=$(az ad app create --display-name "${AGENT_NAME:-tsql-bench-agent}" --sign-in-audience AzureADMyOrg \
  --query appId -o tsv)
AGENT_SP=$(az ad sp create --id "$AGENT_APP" --query id -o tsv)
az rest --method POST --url "https://graph.microsoft.com/v1.0/servicePrincipals/$DOOR_SP/appRoleAssignedTo" \
  --headers 'Content-Type=application/json' \
  --body "{\"principalId\":\"$AGENT_SP\",\"resourceId\":\"$DOOR_SP\",\"appRoleId\":\"$ROLE_ID\"}" -o none
AGENT_SECRET=$(az ad app credential reset --id "$AGENT_APP" --display-name bench --years 1 --query password -o tsv \
  2>/dev/null)
cat > .env.entra <<ENV
ENTRA_TENANT=$TENANT
DOOR_APP=$DOOR_APP
DOOR_SP=$DOOR_SP
DOOR_ROLE_ID=$ROLE_ID
AGENT_APP=$AGENT_APP
AGENT_SP=$AGENT_SP
AGENT_SECRET=$AGENT_SECRET
AUTO_PASSWORD=Au1!$(openssl rand -base64 24 | tr -dc 'A-Za-z0-9' | head -c 20)
ENV
chmod 600 .env.entra
echo "entra apps: door ${DOOR_APP:0:8}..., agent ${AGENT_APP:0:8}... (bench/.env.entra)"
