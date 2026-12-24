# duckdb-tsql - Development Guidelines

**T-SQL for DuckDB.** One extension, `tsql`: a dialect for DuckDB's PEG parser that parses T-SQL into DuckDB's own
AST (a batch starts with the marker `TSQL`), and a TDS server - the door - so that a SQL Server linked server, SSMS,
sqlcmd, Elastic Query and Power BI talk to DuckDB as to a SQL Server. It serves on its own, as quack does; duckdb-acl
joins through hooks named in settings.

Read **[specs/001-tsql-extension/spec.md](specs/001-tsql-extension/spec.md)** for the decisions the repository starts
from and **[docs/design.md](docs/design.md)** for the whole design: the dialect, the door, authentication, what acl
needs, the hugr cluster, the SQL Server recipes and what clients send (captured on the bench). The research behind
them is local and gitignored: `design/001-founding-research/` (Russian; the door's dated decisions in `tds-door.md`,
the function catalog in `functions/`).

## Technology

- **Language**: C++17 (DuckDB extension standard).
- **Pins** - one release line, bumped together in one commit (`docs/UPDATING.md`):

  | Piece | Where | Pin |
  | --- | --- | --- |
  | duckdb | submodule `duckdb/` | `v2.0.1` (`8d78114e90a`), the v2.0-cyanoptera line |
  | extension-ci-tools | submodule `extension-ci-tools/` | branch `v2.0-cyanoptera` |
  | CI reusable workflows | `.github/workflows/distribution.yml`, `release.yml` | `@v2.0-cyanoptera`, `duckdb_version: v2.0.1` |
  | mssql-extension (the TDS codecs) | submodule `third_party/mssql-extension/` | `e6439962` on main; it must pin the same DuckDB version |

- **Dependencies**: `openssl` and `simdutf` through vcpkg, at mssql-extension's overrides (openssl 3.6.0, simdutf 6.1.1):
  since DuckDB v2.0.1 two extensions built together may not override one port differently. A build directory configured
  without the vcpkg toolchain keeps taking the machine's own libraries: remove it (`smoke_load.sh` catches it).
- **Platforms**: those of mssql-extension - linux_amd64, linux_arm64, osx_arm64, windows_amd64, windows_amd64_mingw;
  no wasm (the door needs sockets). `distribution.yml`, `release.yml` and `description.yml` name the excluded ones.
- **Release**: set `version` and `ref` in `description.yml`, then tag `vX.Y.Z`: `release.yml` builds and publishes it.

## Project structure

```text
src/
  tsql_extension.cpp     # entry: the dialect, tsql_transpile, the T-SQL types and functions
  tsql_tokenizer.cpp     # lexical rewrites ([name], @v, #t, 0x..) with offsets mapped back to the source
  tsql_dialect.cpp       # the grammar delta on DuckDB's PEG grammar
  tsql_rewriter.cpp      # the AST rewrites: TOP, variables, collations, function mappings
  tsql_types.cpp         # MSSQL_VARCHAR(n): its casts and common type; tsql_length
  tsql_variables.cpp     # the declarations beside a text: "@a int, @b nvarchar(50)"
  tsql_row_stream.cpp    # the door's values: DuckDB chunks to TDS rows, over mssql-extension's codecs
  tds_door.cpp           # tsql_serve, tsql_stop, the settings; the listener, and how a door ends with its database
  tds_connection.cpp     # one client: login, then its frames and packets go to the lanes
  tds_lane.cpp           # one MARS session: packets, windows, one request at a time, cancel; knows no DuckDB
  tds_worker.cpp         # its requests: batches, transactions, results, error numbers; knows no packets
  tds_worker_calls.cpp   # its calls: sp_executesql, prepared handles, the describe procedures
  tds_call.cpp           # a call read from the wire: the procedure and its arguments
  tds_describe.cpp       # the answers of the describe procedures
  tds_session.cpp        # what MARS sessions share: the login, the environment, the transaction, who may run
  tds_login.cpp          # the tsql_login secret: a scrypt verifier
  tds_channel.cpp        # TLS, inside PRELOGIN (TDS 7.x) or first (TDS 8)
  tds_socket.cpp         # sockets on Linux, macOS and Windows
  tds_thread.cpp         # threads with a stack DuckDB's planner fits in
  tds_wire.cpp           # PRELOGIN, LOGIN7, the tokens of an answer
  mssql_codec_stubs.cpp  # names the codec files mention and never call (spec 002)
  include/
test/cpp/                # what SQL cannot reach (make test-cpp)
test/sql/                # sqllogictests: parsing (tsql_transpile) and execution through TSQL
bench/                   # a logging TDS proxy in front of SQL Server 2025, scenarios, Entra and Azure recipes,
                         #   captures of what clients send (bench/README.md)
docs/design.md           # the design
specs/                   # one lightweight spec per feature, NNN-slug/spec.md (specs/README.md)
scripts/ci/              # smoke_load.sh, assert_ran.sh, prune_vcpkg_cache.sh
design/                  # LOCAL, gitignored: research topics NNN-topic/
```

## Commands

```sh
git submodule update --init         # no --recursive: nothing below the submodules is needed
make vcpkg-setup                    # once: a local vcpkg (or set VCPKG_TOOLCHAIN_PATH)
GEN=ninja make                      # release: duckdb CLI + unittest + tsql (statically linked, and the loadable)
GEN=ninja make debug

build/release/test/unittest 'test/sql/*'    # the sqllogictest suite (what CI runs)
make test-cpp                               # the C++ tests
scripts/ci/smoke_load.sh                    # the loadable, out of tree: tsql_transpile and a TSQL batch
find src \( -name '*.cpp' -o -name '*.hpp' \) | xargs clang-format -i   # pin: clang_format==11.0.1 (pip)
make format-check                           # duckdb's format.py over src + test
make tidy-check                             # clang-tidy over src; what the distribution's code-quality job runs
```

Build outputs: CLI `build/release/duckdb`, loadable `build/release/extension/tsql/tsql.duckdb_extension`, test binary
`build/release/test/unittest`.

The bench needs Docker (`bench/docker/up.sh`); its Entra and Azure parts create app registrations and paid resources
- run them only with the owner's go-ahead, and tear them down after (`entra/down.sh`, `azure/down.sh`).

**Test rules**: a `.test` file's `# group:` equals its directory name (`[sql]`) - duckdb's `format.py` rewrites
anything else. `require <ext>` resolves only statically linked extensions and duckdb's autoloadable list (ICU is
statically linked for the tests). CI's `scripts/ci/assert_ran.sh` floor keeps a silently skipped suite from passing.

## Code style

- DuckDB's conventions: tabs for indentation, at most 120 columns, `[u]int(8..64)_t` and `idx_t`,
  `unique_ptr`/`optional_ptr`/`reference`, never raw pointers or `const_cast`, braces always, short comments.
  `clang-format` (pin 11.0.1) before committing.
- Names: files `snake_case`, types and functions `PascalCase`, variables `snake_case`.
- Prefer sqllogictest; every feature lands with tests. A grammar change lands with `tsql_transpile` cases showing
  what the T-SQL becomes.
- The door's threads never hold the database: they take a `weak_ptr`, and every DuckDB connection they open is counted
  (`TdsReferences`), so a door notices that only its own connections keep a closed database open. A thread of the door
  never waits for the door to stop. Passwords never reach a log or an error.
- mssql-extension's files are compiled as they are, never edited here; what tsql needs from them goes upstream.

## Security rules

- Passwords, tokens and session handles never reach a log, an error message or an audit event. Credentials reach
  hooks as bound parameters, never as SQL text.
- A `tsql_login` secret holds a verifier, never the password.
- The bench's `.env*`, `tls/` and `logs*/` are never committed; captures carry placeholders for tenant and application
  ids, and the proxy redacts `PASSWORD = '...'` and `SECRET = '...'` only - check a capture before committing it.

## License

Business Source License 1.1, as hugr-node and tresor-server (`LICENSE`). Code from others keeps its license and is
listed in `NOTICE`: keep it current. mssql-extension's codec files (MIT, hugr lab) are compiled in and listed there.

## Process

One spec per feature in `specs/` (`specs/README.md`): write it first, implement with tests, keep it current, set its
status when it lands, supersede rather than rewrite.
