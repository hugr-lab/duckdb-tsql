# Bench: what SQL Server and its clients send to a TDS server

A logging TDS proxy in front of a real SQL Server 2025, driven by SQL Server itself (linked server, Agent) and by
Azure SQL Database (Elastic Query). It records exactly what a client sends and what it expects back, which is the
surface the `tsql` door has to answer. The captures of the first runs are in `captures/`; the conclusions are in
[docs/design.md](../docs/design.md) ("What clients send").

Requirements: Docker, Python 3, `openssl`. The Entra part needs the Azure CLI signed in to a tenant where you may
create app registrations and assign app roles. The Azure and SSMS parts need a subscription.

## The proxy (`proxy.py`)

One asyncio file, no dependencies. Every mode logs requests (PRELOGIN, LOGIN7 without the password, SQL batch text, RPC
names and parameters, TRANS_MGR) and a summary of every response (column metadata, the first rows, DONE, errors,
ENVCHANGE) to `<LOGDIR>/capture.log` and `capture.jsonl`, tagged with the scenario name read from
`<LOGDIR>/scenario`.

| mode | set by | what it does |
| --- | --- | --- |
| plain | (default) | rewrites PRELOGIN encryption to "not supported" both ways, so the session is readable; the client must allow it (`Encrypt=Optional`) |
| TLS | `TLS_CERT`, `TLS_KEY` | terminates TLS inside PRELOGIN (TDS 7.x) toward the client, plain toward the server - what the door must do |
| FEDAUTH | TLS plus `FEDAUTH_STS`, `FEDAUTH_SPN`, `UPSTREAM_USER`, `UPSTREAM_PASSWORD` | ends the client's login itself, as the front would: its own PRELOGIN answer (FEDAUTHREQUIRED, MARS echoed), FEDAUTHINFO with the given STS and SPN, the FEDAUTH_TOKEN (claims logged, never the token, signature not verified), then its own SQL login upstream with a rebuilt LOGIN7 and a FEDAUTH ack added to FEATUREEXTACK |

- `touch <LOGDIR>/kill` closes every open connection (FIN), as a front closing idle connections would.
- `LOG_STDOUT=1` copies the log to stdout (ACI has no other way out).
- `PASSWORD = '...'` and `SECRET = '...'` in any logged text are redacted. FEDAUTH feature data and FEDAUTH_TOKEN bytes
  are never logged.

## Local bench

```sh
docker/up.sh           # network, SQL Server 2025 (Agent on), the plain proxy, capdb/localdb and linked server DUCK
./run.sh               # scenarios 01-25 through DUCK; or ./run.sh scenarios/07_fourpart_agg.sql
python3 analyze.py     # logs/capture.jsonl -> logs/summary.md: every request kind and what answered it
docker/down.sh
```

- `bench/.env` (from `.env.example`, chmod 600) holds `BENCH` (container prefix, default `tdscap`), `MSSQL_PORT`
  (127.0.0.1, default 14331), the image and the generated `sa` password. `./sql.sh` runs T-SQL as `sa`.
- `capdb` is the "remote" side (`t1` with most types, `t2`, view `v1`), `localdb` the local one; `DUCK` points
  `MSOLEDBSQL` at the proxy, which forwards to the same instance (a loopback: fine for reads, DTC fails with 3910).

| scenarios | what |
| --- | --- |
| 01-03 | test the linked server, OPENQUERY with a constant and a table |
| 04-12 | four-part names: full scan, int/string filters, aggregate, TOP+ORDER, remote and local joins, a parameter, a view |
| 13-14 | `EXEC (...) AT DUCK`; the metadata rowset procedures |
| 15-18 | INSERT, UPDATE, DELETE, SELECT INTO #temp |
| 19-22 | collation compatible, more predicates, functions, GROUP BY |
| 23-25 | multi-row INSERT...SELECT, a trigger with four-part DML (MSDTC), a trigger with EXEC AT |
| 26-28 | idle close: run with `./run_kill.sh scenarios/26_kill_idle_same_session.sql 3` |
| 30-31 | Elastic Query (Azure, below) |

### Idle close (26-28)

`./run_kill.sh <scenario> <seconds>` touches the kill trigger while the scenario waits between two queries. Expected:
the second query runs on a new connection with a new LOGIN7, without an error - OPENQUERY (26), four-part names (27),
inside `BEGIN TRAN` (28). The new LOGIN7 is a plain login (its SESSIONRECOVERY feature is empty): SQL Server's pool
dropped the dead connection.

### TLS

`docker/proxy_tls.sh` starts `<BENCH>-proxy-tls` on :14332 with a self-signed certificate in `bench/tls`.
`./sql.sh` cannot reach it (it targets localhost); use
`docker exec ... sqlcmd -S <BENCH>-proxy-tls,14332 -U sa -N -C`.

## Entra: FEDAUTH and SQL Server Agent

```sh
entra/up.sh          # app registrations: the door (api://<appId>, role "automation") and an agent SP with a secret
entra/claims.sh      # sanity: a client-credentials token of the agent - aud, azp, roles
entra/proxy_fed.sh   # <BENCH>-proxy-fed on :14333 in FEDAUTH mode (this tenant's STS, api://<door> as SPN)
entra/run.sh         # linked server DUCK_ENTRA, login hugr_automation, an Agent job; query, run the job, show claims
entra/down.sh        # drops them, deletes the app registrations and purges them from the deleted items
```

Expected (first run, 2026-11-03):

- PRELOGIN with `FEDAUTHREQUIRED=01` and `MARS=01`; LOGIN7 with FEDAUTH library 2 (MSAL), workflow 1, echo 1.
- The driver takes the STS and SPN from the proxy's FEDAUTHINFO and comes back with a token for our audience:
  `aud` = the door app, `azp` = the agent, `roles: ["automation"]`, 65 minutes.
- `hugr_automation` (not sysadmin) queries `DUCK_ENTRA` directly, and the Agent job it owns succeeds
  ("Executed as user: hugr_automation").

Pitfalls the bench found:

- A proxy that answers MARS=0 is refused by MSOLEDBSQL ("MARS was specified ... not supported"). SMP starts after the
  login, so echoing the client's MARS and forwarding bytes is enough.
- A login that is not sysadmin gets 7416 ("no login-mapping exists") with any `@provstr`. `User ID=<remote user>` in
  the provider string fixes it (`sp_addlinkedserver` documents it).
- `sp_addlinkedserver` adds a default self-mapping. With Entra in the provider string, a login without its own mapping
  sends its own SQL name and password to Entra as client id and secret. Always `sp_droplinkedsrvlogin <srv>, NULL`.
- `TrustServerCertificate=Yes` with a self-signed certificate works on SQL Server 2025 on Linux without registry
  settings.

## Azure: Elastic Query

```sh
docker/up.sh        # the local bench: its sqlcmd does the setup
azure/up.sh         # resource group, Azure SQL Database (free offer) as the head, ACI: SQL Server + TLS proxy + certbot
azure/query.sh      # scenarios 30 (queries) and 31 (idle close); the proxy's log -> logs/eq_capture.log
azure/stop.sh       # no compute while stopped; azure/resume.sh starts it again (new certificate, backend recreated)
azure/down.sh       # deletes the resource group
```

- Secrets go to `bench/.env.azure` (chmod 600). The ACI YAML with the `sa` password is rendered to a 0600 temp file and
  removed after the create.
- Elastic Query requires encryption and validates the chain: a self-signed certificate is refused ("certificate chain
  was issued by an authority that is not trusted"). certbot gets a Let's Encrypt certificate for the ACI name over
  HTTP-01 - the name then appears in the public Certificate Transparency logs.
- Cost: ACI 2.5 vCPU / 5 GB while running (a few euros a day); the head database is free and pauses itself.
- The scripts are the commands of the first run put together; the first run itself was by hand.

Expected: all queries pass; no metadata requests; filters and LIKE pushed down, TOP/ORDER BY and GROUP BY not; one
connection per head session; an idle close survived (new connection, new login).

## SSMS (`ssms/`)

SSMS 22 on a Windows VM in Azure, next to SQL Server 2025: what its Object Explorer shows and sends. Nothing can connect to the VM;
it is driven by `az vm run-command`, and files go through a private container of the same group.

```sh
ssms/up.sh                       # resource group, VM (D4ds_v6, about 0.4 EUR an hour, switched off at 22:00 UTC), storage
ssms/prepare.sh                  # SSMS, a desktop that logs in by itself, a restart: about 20 minutes
ssms/duck.sh <run id>            # the windows_amd64 build of that distribution.yml run serves a door on the VM; linked server DUCK
ssms/walk.sh -Linked,DUCK 60     # SSMS expands it; screenshots, walk.log and duck.txt -> logs-ssms/
ssms/down.sh                     # deletes the resource group and .env.ssms
```

- `duck.sql` is the check of a linked server: `sp_catalogs`, `sp_tables_ex`, `sp_columns_ex`, four-part names, a nested schema, a join
  pushed as one query, parameters of `EXEC ... AT`, rows as JSON. It runs anywhere with `DOOR` and `DOOR_PASSWORD` in the environment.
- To record what SSMS itself asks a SQL Server: `bash -c '. ssms/common.sh; remote ssms/sql.ps1'` makes a sample database, a linked
  server that leads back (LOOP) and an event session writing to `C:\bench\out`; then `ssms/walk.sh`.
- The passwords are made for the VM and die with it: the administrator's is in `.env.ssms`, the door's never leaves the VM. The first
  one and the storage key are arguments of `az`, so other users of your machine could see them while it runs.
- The door's DuckDB is pinned in `door.ps1` with its checksum (docs/UPDATING.md).

Expected: `mart`, `memory` and `shop` under DUCK, `archive.eu.orders` and `sales.eu.orders` among the tables of `shop`, empty system folders.
Run on 2026-12-26 with SSMS 22.13 and SQL Server 17.0.1000.7: as expected.

## Captures (`captures/`)

| file | what |
| --- | --- |
| `linked_server.log`, `.jsonl.gz`, `_summary.md` | scenarios 01-28, MSOLEDBSQL 19 from SQL Server 2025 (CU8) |
| `tls.log` | sqlcmd through the TLS proxy |
| `entra_fedauth.log` | the FEDAUTH login of the linked server and of the Agent job (claims only) |
| `elastic_query.log` | Elastic Query from Azure SQL Database through the ACI proxy |
| `results/*.out` | what sqlcmd printed per scenario |

Tenant, application and principal ids are replaced by placeholders (`<tenant-id>`, `<door-app-id>`, ...); no password,
secret or token is in them (checked on export).

## Secrets

- `.env`, `.env.entra`, `.env.azure`, `.env.ssms`, `tls/`, `logs*/` are never committed (`.gitignore`).
- Credentials reach containers through the environment (`-e NAME` without a value, `secureValue` in ACI), never the
  command line. `ssms/` is the exception: see there.
- Anything sent through the proxy is logged: redaction covers `PASSWORD = '...'` and `SECRET = '...'`, nothing else.
  Setting up a login through the proxy before the redaction existed leaked a test password into an ACI log once; the
  group was recreated and the password rotated.
