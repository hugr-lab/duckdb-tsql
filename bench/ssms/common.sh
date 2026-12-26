# Shared by the SSMS bench. Secrets live in bench/.env.ssms, made on the first run and never committed.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
RG=rg-tsqldoor-ssms
VM=tsqldoor-ssms
LOC=${AZ_LOC:-germanywestcentral}
if [ ! -f .env.ssms ]; then
  (umask 077; printf 'WIN_USER=bench\nWIN_PASSWORD=%s\n' "$(openssl rand -hex 14)Aa1!" > .env.ssms
    printf 'STORAGE=tsqldoor%s\n' "$(openssl rand -hex 6)" >> .env.ssms)
fi
. ./.env.ssms

# a PowerShell script on the VM, as SYSTEM: remote <file> [name=value ...]
remote() {
  local file=$1; shift
  az vm run-command invoke -g "$RG" -n "$VM" --command-id RunPowerShellScript --scripts @"$file" \
    ${1:+--parameters "$@"} --query 'value[].message' -o tsv
}

# files go through a private container of the group's own: run-command answers with 4 KB at most
storage_key() { az storage account keys list -g "$RG" -n "$STORAGE" --query '[0].value' -o tsv; }
files_url() {
  local sas
  sas=$(az storage container generate-sas --account-name "$STORAGE" --account-key "$(storage_key)" -n files \
    --permissions rwcl --expiry "$(date -u -v+4H '+%Y-%m-%dT%H:%MZ' 2>/dev/null || date -u -d '+4 hours' '+%Y-%m-%dT%H:%MZ')" \
    --https-only -o tsv)
  # run-command puts a parameter into PowerShell unquoted: & and | would end it there
  printf '%s' "https://$STORAGE.blob.core.windows.net/files|$sas" | base64 | tr -d '\n='
}
push_files() {
  local f
  for f in "$@"; do
    az storage blob upload --account-name "$STORAGE" --account-key "$(storage_key)" -c files -f "$f" \
      -n "$(basename "$f")" --overwrite --no-progress -o none
  done
}
pull_file() {
  az storage blob download --account-name "$STORAGE" --account-key "$(storage_key)" -c files -n "$1" -f "$2" --no-progress -o none
}
