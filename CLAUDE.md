# duckdb-tsql - Development Guidelines

**T-SQL for DuckDB.** One extension, `tsql`: a dialect for DuckDB's PEG parser that parses T-SQL into DuckDB's own
AST (a batch is the statement `TSQL <literal>`), and a TDS server - the door - so that a SQL Server linked server, SSMS,
sqlcmd, Elastic Query and Power BI talk to DuckDB as to a SQL Server. It serves on its own, as quack does; duckdb-acl
joins through a C++ contract (spec 002).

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
  | mssql-extension (the TDS codecs) | submodule `third_party/mssql-extension/` | `2beefcaa` on main; it must pin the same DuckDB version |

- **Dependencies**: `openssl` and `simdutf` through vcpkg, at mssql-extension's overrides (openssl 3.6.0, simdutf 6.1.1):
  since DuckDB v2.0.1 two extensions built together may not override one port differently. A build directory configured
  without the vcpkg toolchain keeps taking the machine's own libraries: remove it (`smoke_load.sh` catches it).
- **Platforms**: those of mssql-extension - linux_amd64, linux_arm64, osx_arm64, windows_amd64, windows_amd64_mingw;
  no wasm (the door needs sockets). `distribution.yml`, `release.yml` and `description.yml` name the excluded ones.
- **Release**: read `website/docs/` and `docs/extension-page/page.md` against the release first: the tag freezes both. Set `version` and
  `ref` in `description.yml` and the version in `getting-started.md` and `index.md` (`check_docs_version.py` compares them), then tag
  `vX.Y.Z`: `release.yml` builds and publishes it.

## Project structure

```text
tsql_sources.cmake       # what tsql compiles and links, for its own build and for an embedder (spec 012)
src/
  tsql_extension.cpp     # entry: the dialect, tsql_transpile, the T-SQL types and functions
  tsql_tokenizer.cpp     # lexical rewrites ([name], @v, #t, 0x..) with offsets mapped back to the source
  tsql_statement.cpp     # TSQL <literal> [(a := 1)]: the rule in DuckDB's grammar, on every connection (spec 004)
  tsql_dialect.cpp       # the grammar delta on DuckDB's PEG grammar
  tsql_depth.cpp         # the depth of chains of tables, joins and set operations, counted by the grammar
  tsql_rewriter.cpp      # the AST rewrites: TOP, variables, collations, function mappings; types go outside of the query (spec 007)
  tsql_quack.cpp         # QUACK <text>: DuckDB's own SQL, read by its built-in grammar (spec 005); the first word of a text, ATOMIC too (spec 017)
  tsql_schema.cpp        # [a.b] as the path of a nested schema (spec 008); any other schema is the one written, dbo too (spec 006)
  tsql_convert.cpp       # what CONVERT with a style and + become: tsql_format, tsql_money_text, tsql_date_text, tsql_bytes, tsql_add (specs 003, 009)
  tsql_metadata.cpp      # what a linked server asks: sys.sp_..._rowset and the schema lock as SELECTs, tsql_wire_type (specs 006, 008)
  tsql_text.cpp          # tsql_text(x): the type of CASE, COALESCE, UPPER and the like, by what they are made of (spec 007)
  tsql_aggregate.cpp     # the results of SUM, AVG, COUNT in T-SQL's types, the order of uniqueidentifier (spec 007)
  tsql_number.cpp        # under a cast to a number: tsql_whole, tsql_number_text (spec 009)
  tsql_time.cpp          # around and under a cast to a time: tsql_time_scale, tsql_datetime, tsql_time (spec 009)
  tsql_operators.cpp     # ^, the division of decimals, LIKE with [abc], SOUNDEX, the rows of TOP n PERCENT (spec 007)
  tsql_binary.cpp        # TSQL_VARBINARY(n), TSQL_BINARY(n) and their casts (spec 007)
  tsql_types.cpp         # TSQL_[N]VARCHAR(n), TSQL_[N]CHAR(n): casts and common types; mssql's types by name; tsql_length
  tsql_variables.cpp     # the types and checks of the declarations beside a text
  tsql_row_stream.cpp    # the door's values: DuckDB chunks to TDS rows, over mssql-extension's codecs
  tds_door.cpp           # tsql_serve, tsql_stop, tsql_connections, tsql_doors, the settings; the listener, and the end with the database
  tds_connection.cpp     # one client: login, then its frames and packets go to the lanes
  tds_lane.cpp           # one MARS session: packets, windows, one request at a time, cancel; knows no DuckDB
  tds_worker.cpp         # its requests: batches, transactions, results, error numbers; knows no packets
  tds_worker_calls.cpp   # its calls: sp_executesql, prepared handles, the describe procedures
  tds_call.cpp           # a call read from the wire: the procedure and its arguments
  tds_describe.cpp       # the answers of the describe procedures
  tds_session.cpp        # what MARS sessions share: the login, the environment, the transaction, who may run
  include/tsql_embedding.hpp # for an extension that has tsql built in: IsLoaded, Load (spec 012)
  tds_platform_link.cpp  # a client's session of the platform (acl), over the contract in include/tds_platform.hpp
  tds_login.cpp          # the tsql_login secret: a scrypt verifier
  tds_scrypt.cpp         # scrypt in DuckDB's memory: OpenSSL's own takes it from malloc
  tds_memory.cpp         # what the door allocates, counted in DuckDB's buffer pool: buffers, rows that wait for the client (spec 010)
  tds_value_size.cpp     # what a column's values take as a copy or as text, before they are made (spec 010)
  tds_certificate.cpp    # the door's certificate, which changes while it serves; its files or the tsql_certificate secret (spec 014)
  tds_ticket.cpp         # one request for the platform's queue, and what a door counts (spec 010)
  tds_channel.cpp        # TLS, inside PRELOGIN (TDS 7.x) or first (TDS 8)
  tds_socket.cpp         # sockets on Linux, macOS and Windows
  tds_thread.cpp         # threads with a stack DuckDB's planner fits in
  tds_wire.cpp           # PRELOGIN, LOGIN7, the tokens of an answer
  mssql_codec_stubs.cpp  # names the codec files mention and never call (spec 002)
  include/
test/cpp/                # what SQL cannot reach (make test-cpp)
test/embedding/          # an extension that has tsql built in, as duckdb-acl will: test_door.cpp against it
test/clients/            # ODBC, FreeTDS, go-mssqldb and sqlcmd against the door, compared with SQL Server's recorded answers; load
test/sanitizers/         # a CMake project that builds it with a sanitizer (scripts/ci/sanitize.sh)
test/sql/                # sqllogictests: parsing (tsql_transpile) and execution through TSQL
bench/                   # a logging TDS proxy in front of SQL Server 2025, scenarios, Entra, Azure and SSMS recipes,
                         #   captures of what clients send (bench/README.md)
docs/design.md           # the design
website/                 # the docs site (Docusaurus): website/docs/*.md are the user's documentation. pages.yml publishes main as "Next" and
                         #   each release tag as its version; docs-build.yml is the check of a pull request
                         #   website/corrections/X.Y.Z/ replaces pages of a released version, whose tag stays as it is
docs/extension-page/     # tsql's page on hugr-lab.com/extensions, which the site takes from the latest release's tag
specs/                   # one lightweight spec per feature, NNN-slug/spec.md (specs/README.md)
scripts/ci/              # smoke_load.sh, assert_ran.sh, check_symbols.sh, sanitize.sh, prune_vcpkg_cache.sh, check_docs_links.py, check_docs_version.py,
                         #   package_release.sh (the archives of a release)
design/                  # LOCAL, gitignored, Russian: research NNN-topic/, SESSION-KICKOFF.md, tools/
```

## Commands

```sh
git submodule update --init         # no --recursive: nothing below the submodules is needed
make vcpkg-setup                    # once: a local vcpkg (or set VCPKG_TOOLCHAIN_PATH)
GEN=ninja make                      # release: duckdb CLI + unittest + tsql (statically linked, and the loadable)
GEN=ninja make debug

build/release/test/unittest 'test/sql/*'    # the sqllogictest suite (what CI runs)
make test-cpp                               # the C++ tests
test/clients/run.sh                         # the real clients (python3, go 1.26); a changed program: record it again
test/clients/linked_server.py                # by hand: a real SQL Server reads the door's tables (its header says how)
test/clients/linked_pushdown.py              # by hand too: 380 queries through a linked server; `record` writes what it pushes
scripts/ci/smoke_load.sh                    # the loadable, out of tree: tsql_transpile and a TSQL batch
find src \( -name '*.cpp' -o -name '*.hpp' \) | xargs clang-format -i   # pin: clang_format==11.0.1 (pip)
scripts/ci/sanitize.sh address|thread       # Linux: the C++ tests under ASan+UBSan or TSan, against the release's DuckDB
make format-check                           # duckdb's format.py over src + test
(cd website && npm ci && npx docusaurus build)   # the docs site; a broken link fails it
make tidy-check                             # clang-tidy over src; what the distribution's code-quality job runs
```

Build outputs: CLI `build/release/duckdb`, loadable `build/release/extension/tsql/tsql.duckdb_extension`, test binary
`build/release/test/unittest`.

The bench needs Docker (`bench/docker/up.sh`); its Entra, Azure and SSMS parts create app registrations and paid resources
- run them only with the owner's go-ahead, and tear them down after (`entra/down.sh`, `azure/down.sh`, `ssms/down.sh`).

**Test rules**: a `.test` file's `# group:` equals its directory name (`[sql]`) - duckdb's `format.py` rewrites
anything else. `require <ext>` resolves only statically linked extensions and duckdb's autoloadable list (ICU is
statically linked for the tests). CI's `scripts/ci/assert_ran.sh` floor keeps a silently skipped suite from passing.

## Code style

- DuckDB's conventions: tabs for indentation, at most 120 columns, `[u]int(8..64)_t` and `idx_t`,
  `unique_ptr`/`optional_ptr`/`reference`, never raw pointers or `const_cast`, braces always, short comments.
  `clang-format` (pin 11.0.1) before committing.
- Names: files `snake_case`, types and functions `PascalCase`, variables `snake_case`.
- Our code lives in `namespace duckdb::tsql`, only `TsqlExtension` directly in `duckdb`. Within it `parser` (the tokenizer, the
  dialect, the rewriter, `TSQL <literal>`, declarations) and `door` (every `tds_*` file and the row stream). Between them a name is
  written with its namespace, without `using`. DuckDB's classes are declared ahead in `duckdb`, never inside ours.
- Prefer sqllogictest; every feature lands with tests. A grammar change lands with `tsql_transpile` cases showing
  what the T-SQL becomes.
- **The door never reads a client's text**: no dividing, searching or rewriting of SQL outside the PEG grammars (the owner,
  2026-12-25; spec 004).
- The door's threads never hold the database: they take a `weak_ptr`, and every DuckDB connection they open is counted
  (`TdsReferences`), so a door notices that only its own connections keep a closed database open. A thread of the door
  never waits for the door to stop. Passwords never reach a log or an error.
- **SQL Server's behaviour is repeated only where a query would silently answer something else** (the owner, 2026-12-24):
  where NULL sorts, yes; padding, `nvarchar` as a type of its own, the order of mixed `sql_variant` values, no. The rest is a
  difference, listed in the spec. Text is UTF-8 compared by its bytes.
- What the door sends is compared with SQL Server 2025: the same client program against both, line by line.
- mssql-extension's files are compiled as they are, never edited here; what tsql needs from them goes upstream.

## Security rules

- Passwords, tokens and session handles never reach a log, an error message or an audit event. Credentials reach
  hooks as bound parameters, never as SQL text.
- A `tsql_login` secret holds a verifier, never the password.
- The bench's `.env*`, `tls/` and `logs*/` are never committed; captures carry placeholders for tenant and application
  ids, and the proxy redacts `PASSWORD = '...'` and `SECRET = '...'` only - check a capture before committing it.

## License

Business Source License 1.1 (`LICENSE`): internal use is free, a part of a commercial product is not;
duckdb-acl with tsql in it is free until its TDS door is used. Code from others keeps its license and is
listed in `NOTICE`: keep it current. mssql-extension's codec files (MIT, hugr lab) are compiled in and listed there.

## Languages

- **Everything that is committed is in English**: code, comments, identifiers, error messages, specs, docs, tests, commit
  messages, branch names, pull requests. Text in another language appears only as test data.
- **`design/` is in Russian** and never committed (`.gitignore`). A committed file makes sense without it: a spec repeats
  the reasons it needs and does not rest on a local note.
- Talk to the owner in Russian.

## Documentation for users

Which text to update and when (docs site, changelog, the page on hugr-lab.com/extensions) is in the skill
`extension-docs`. Use it before a pull request that changes what users see and before a release.

## Working process

A feature goes through three stages, each with its own place:

| Stage | Where | Language | Done when |
| --- | --- | --- | --- |
| research and design | `design/NNN-topic/`, local | Russian | the owner has decided the open questions |
| the spec | `specs/NNN-slug/spec.md` | English | the owner has accepted it |
| code and tests | a branch `NNN-slug`, a pull request per step | English | merged, the spec says `implemented` |

1. **Design.** Explore, probe and measure in `design/NNN-topic/` (`design/README.md` has the rules). Mark what is checked,
   what is a proposal and what the owner decided, with the date. A decision changes only by the owner's word.
2. **Spec.** Distil the design into a spec (`specs/README.md`), status `draft`. **No code of the feature before the owner
   accepts it.** A fix or a small change needs no spec of its own: it updates the spec whose behaviour it changes.
3. **Branch.** `main` is protected: every change is a pull request that leaves the tree working. Split a large feature into
   steps and list them in the spec.
4. **Tests** land with the code, and so does the page of `website/docs/` that the change makes wrong or incomplete. A claim about speed, a client or another database is measured before it is written down.
5. **Review before every commit**: read the whole staged diff as a reviewer would - bugs, edge cases, leftovers, secrets,
   missing tests - and fix what you find. **Review the whole branch once more before opening a pull request** and after later
   pushes to it. Say in the report what the review found.
6. **Pull request.** The required checks build Linux only. For the other platforms run
   `gh workflow run distribution.yml --ref <branch>` and wait for it. **Merge only when the owner said so**, at the commit that
   was tested (`gh pr merge --merge --match-head-commit <sha>`).
7. **Afterwards** set the spec's status, its row in the index and this file, and bring `design/SESSION-KICKOFF.md` up to
   date: it is what the next session starts from.

A failed check is explained before it is run again. Report what was not checked as plainly as what was.

### Starting a session

Open it in this clone. Read this file, `specs/README.md`, then `design/SESSION-KICKOFF.md` (local): the state, the next step,
the owner's decisions that are still open. Then name the next step to the owner and wait for the word.

### Limits

- DuckDB is never forked or patched, and a submodule's files are never edited here: a change goes to that repository.
- Work in this repository only. Another one is read, and changed only when the owner says so.
- Docker containers get names beginning with `tsqldoor-`; those of other projects are not touched.
- Cap DuckDB's memory in every run that may grow: `SET memory_limit = '16GB'` or less.
- Paid or shared resources (Azure, Entra) only with the owner's go-ahead, and removed afterwards.
- An open hole in another project never goes into a public file, commit or pull request.
