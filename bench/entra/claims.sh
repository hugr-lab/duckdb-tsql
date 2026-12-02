#!/bin/bash
# Entra bench, sanity check: a client-credentials token of the agent for api://<door>/.default - prints its claims only.
set -euo pipefail
cd "$(dirname "$0")/.."
set -a; . ./.env.entra; set +a
curl -s -X POST "https://login.microsoftonline.com/$ENTRA_TENANT/oauth2/v2.0/token" \
  --data-urlencode "client_id=$AGENT_APP" --data-urlencode "client_secret=$AGENT_SECRET" \
  --data-urlencode "scope=api://$DOOR_APP/.default" --data-urlencode "grant_type=client_credentials" | python3 -c '
import sys, json, base64
r = json.load(sys.stdin)
if "access_token" not in r:
    sys.exit(str({k: r.get(k) for k in ("error", "error_description")}))
p = r["access_token"].split(".")[1]; p += "=" * (-len(p) % 4)
c = json.loads(base64.urlsafe_b64decode(p))
print({k: c.get(k) for k in ("aud", "iss", "ver", "azp", "roles", "tid")})'
