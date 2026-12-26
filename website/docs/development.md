# Development

## Build

```sh
git clone https://github.com/hugr-lab/duckdb-tsql && cd duckdb-tsql
git submodule update --init      # duckdb, extension-ci-tools and mssql-extension
make vcpkg-setup                 # once: openssl and simdutf come from vcpkg
GEN=ninja make
```

The extension is `build/release/extension/tsql/tsql.duckdb_extension`, and `build/release/duckdb` is a DuckDB of the same version to load it
into, started with `-unsigned`.

## Test

```sh
build/release/test/unittest 'test/sql/*'    # the sqllogictests
make test-cpp                               # what SQL cannot reach: the door, its protocol
test/clients/run.sh                         # real clients, against answers recorded from SQL Server
```

The guide for contributors is [CLAUDE.md](https://github.com/hugr-lab/duckdb-tsql/blob/main/CLAUDE.md), the design is
[docs/design.md](https://github.com/hugr-lab/duckdb-tsql/blob/main/docs/design.md), and each feature has a
[spec](https://github.com/hugr-lab/duckdb-tsql/tree/main/specs).

## These docs

The site is built from `website/` with Docusaurus:

```sh
cd website && npm ci && npx docusaurus start   # live preview
npx docusaurus build                           # what a pull request runs; a broken link fails it
```

**Its versions come from the tags.** At each deploy the pages of every release tag `vX.Y.Z` are taken as that version: the latest release is at
the root, and what is on `main` under *Next*. Nothing is committed for a version.

A link from one page to another is relative (`serving.md#logins`), never a path of the site: such a path leads into another version.
`scripts/ci/check_docs_links.py` checks that.
