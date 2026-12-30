# Spec 012: tsql built into another extension

- **Status**: accepted
- **Date**: 2026-12-26
- **Author**: hugr lab

## Summary

duckdb-acl links tsql into itself, so that a node has one extension with the dialect, the door and the access control. tsql gives it what the other
extensions of the family give (`acl_sources.cmake`, `tresor_sources.cmake`): one CMake file that says what to compile and link, and one function
that registers everything. tsql on its own stays what it is.

**tsql knows none of those that build it in.** Whatever they add is laid over it through the contract: there is no name of another extension in its
code, and no build option for one of them.

## Problem

- The sources, the include directories and the codec files of mssql-extension are listed in this repository's `CMakeLists.txt`, for its own targets.
  Another extension would have to copy them.
- **tsql cannot be registered twice in a database.** Tried with a test extension that has tsql inside (macOS, DuckDB v2.0.1):

  | order | what happens |
  | --- | --- |
  | the host, then `LOAD tsql` | `LOAD` fails, "Dialect "tsql" is already registered"; the host goes on working |
  | `LOAD tsql`, then the host | the host fails in the middle: what it registered before tsql stays, the rest is missing |

  The second one is dangerous for an access control extension: half of it is there.
- **A schema of its own.** When the host registers its functions in a schema of its own, T-SQL breaks: "Scalar Function with name tsql_to_int does
  not exist". The dialect names its functions in `main`. duckdb-acl and hugr-node do not do so today.
- **Symbols.** tsql compiles 49 files of mssql-extension, in that extension's own namespaces. A host linked into a program exports them on Linux, and
  an `mssql` extension loaded beside could be bound to our copies (not tried). duckdb-acl had this with quack (its spec 063).

What works already in the same test: T-SQL statements, the `tsql_login` secret and the functions of the door inside of the host.

## Design

### `tsql_sources.cmake`

Used by our own `CMakeLists.txt` too, so that the list cannot go stale.

```cmake
set(TSQL_EMBEDDED ON)
include(<duckdb-tsql>/tsql_sources.cmake)      # -> TSQL_SOURCES; finds OpenSSL and simdutf
build_static_extension(... ${TSQL_SOURCES})    # the targets of the embedder
build_loadable_extension(... ${TSQL_SOURCES})
tsql_configure_targets(<static> <loadable>)    # -> tsql's own headers, the libraries, winsock on Windows
```

- Paths come from the file's own place (`TSQL_ROOT`), DuckDB's from the build's tree. The embedder checks out our submodule
  `third_party/mssql-extension`, and not our `duckdb`.
- **What belongs to our sources is set on them**, not on the directory or the target: the include directories, the flags of the codec files, hidden
  symbols on GCC and Clang. An embedder compiles several extensions in one directory, and `src/include` of mssql-extension must not get into the
  others.
- `TSQL_EMBEDDED` leaves out the entry point and `TsqlExtension`. `tsql_version()` answers tsql's version, not the embedder's.
- The embedder names `openssl` and `simdutf` in its own `vcpkg.json`, and its versions count. duckdb-acl builds with OpenSSL 3.6.3, we with 3.6.0.
- `Load` starts OpenSSL without its configuration file, for all that use the same copy of it in the process. An embedder that wants the file
  starts OpenSSL first.
- **One list, with the door** (the owner, 2026-12-26). The dialect without the door is not a variant: they share types, the door is not open until somebody opens it, and
  each variant would have to be tested. An embedder without OpenSSL leaves tsql out as a whole.

### Registration

```cpp
// tsql_embedding.hpp
namespace duckdb::tsql {

//! Whether this database has tsql already, as an extension of its own or inside of another one
bool IsLoaded(DatabaseInstance &db);

//! Registers all of tsql for an extension that has it built in, and the platform that decides about the door's clients:
//! null for tsql_login. Throws before it registers anything
void Load(ExtensionLoader &loader, shared_ptr<door::TdsPlatform> platform);

}
```

- **The platform is an argument without a default.** The embedder says who decides about the door's clients. Null is an answer too: the door then has
  its own users, `tsql_login`, as without an embedder. It cannot be forgotten, and tsql need not guess by whom it was built in.
- `Load` refuses, before it changes anything: when tsql is there already; when another platform is registered.
- tsql's functions go into `main`, whatever schema the embedder has for its own: `Load` registers them through an `ExtensionLoader` of its own.
- **The embedder asks `IsLoaded` before it registers anything of its own**, and fails as a whole (the owner, 2026-12-26). The message says what to do: do not load `tsql`
  beside it.
- `LOAD tsql` after the host fails as today, with a message that says where tsql is.
- The contract of `tds_platform.hpp` stays as it is, version 4. An acl without tsql inside registers its platform by `TdsPlatformRegistry`, and the
  loadable tsql finds it.

### What does not change

- The names in SQL: `TSQL`, `tsql_serve`, `tsql_stop`, `tsql_connections`, `tsql_doors`, the settings, the types. Who may call them, the platform
  decides.
- The state of the process: a list of doors to stop at the exit, and DuckDB's allocator, which is taken once. Several databases in a process work.
  acl takes the allocator the same way; in one binary both set the same one.

### License

tsql is under the Business Source License 1.1, duckdb-acl under MIT; both belong to the same licensor. Being built in changes neither: acl's sources
stay under MIT, and its binary contains a part under the BSL.

- **tsql's grant** (`LICENSE`): production use for internal purposes. As a part of a product that is offered commercially, or as a hosted service, it
  needs a commercial license (the owner, 2026-12-26).
- **duckdb-acl stays free with tsql in it** (the owner, 2026-12-26), in commercial products too, as long as nobody uses the TDS door there. The door
  is under tsql's terms in acl as anywhere: free for internal purposes, a commercial license in a product or a hosted service. So tsql is built
  into acl by default.
- **hugr-node** has its own license, the BSL, and that one governs tsql inside of it.

acl's repository, its README and the description of its package say so in a note:

> duckdb-acl is under the MIT license. Its binaries also contain tsql - the T-SQL dialect and the TDS door - which is under the Business Source
> License 1.1 (link). You need no permission as long as you do not use the TDS door. The door is free for your own internal use; in a product or a
> service that you offer commercially it needs a commercial license. This concerns the door only, not the rest of duckdb-acl. A build without tsql
> (`ACL_NO_TSQL=1`) contains nothing under the BSL.

The package's license becomes `MIT AND BUSL-1.1`. The community repository has 15 extensions under the BSL 1.1 today (its clone of 2026-12-19); one
under both licenses was not tried.

## Enforcement & security

- Who decides about the clients of a door inside of a host is written in the host's code, in the call of `Load`.
- Nothing is registered by halves: the refusals come before the first registration, and the host asks before its own.
- Hidden symbols: each binary runs its own copy of the codecs.

## Known limits

- One binary must not have both tsql and mssql-extension linked in statically: they define the same names, at possibly different commits. hugr-node
  loads `mssql` as a loadable, which is fine.
- tsql inside of a host has the version that the host was built with; it is updated with the host.

## Testing

- **A host in our own build** (`test/cpp`, on every platform): an extension that includes `tsql_sources.cmake` with `TSQL_EMBEDDED` and registers a
  toy platform. T-SQL, a client that signs in, `tsql_version()`; a null platform; tsql loaded before and after; two databases; a schema of its own.
- **The loadable beside the host**: `LOAD tsql` refused, the host goes on.
- **Exports**: the host's archive has no visible symbol of `duckdb::tsql`, `duckdb::mssql` or `duckdb::tds` (Linux and macOS,
  `scripts/ci/check_symbols.sh`).
- Everything there is today, as our own build uses the same file.
- Not here: acl's own platform against real clients, `mssql` loaded beside acl on Linux. duckdb-acl tests that.

## Alternatives considered

- **Two loadables, no linking**: works by the contract, but a node would have two files whose versions have to fit, and hugr-node ships one.
- **Linking the finished `libtsql_extension.a`**: it is built against one build of DuckDB, has its own entry point, and the family builds from
  sources.
- **Skip the registration silently when tsql is there already**: then the door of another build, with another contract, would serve acl's clients.
- **Renamed functions inside acl, as `acl_quack_*`**: quack is somebody else's and may be loaded beside. tsql is ours, and T-SQL texts and recipes
  would have to exist twice.
- **Look for the names of access control extensions**, as the door did for `acl` until #42: tsql would depend on those that build it in, and miss
  every new one.
- **duckdb-acl without tsql by default**: one more binary to choose from, only for the license's sake. The note says the same without it.

## Steps

1. `tsql_sources.cmake`, `Load` and `IsLoaded`, the host in the tests. In this repository only. **Built.**
2. A build of duckdb-acl with it, in a copy that is not pushed. **Done** on 2026-12-26, on macOS arm64, with a platform that refuses everybody:
   - It compiles and links without a change here, with acl's OpenSSL 3.6.3 and simdutf 8.2.0 (ours: 3.6.0 and 6.1.1).
   - acl's loadable grows from 82.1 to 84.4 MB.
   - 201 of 202 test files of acl pass, 35 are skipped for what this machine lacks. The one that fails demands a category for every function:
     25 scalar and 4 table functions of tsql have none yet.
   - **acl has to sort them before anybody uses it**: until then it refuses the functions that T-SQL is rewritten to, `tsql_add` for the `+` of texts
     and `tsql_sum` for `SUM`, among them. The table functions (`tsql_serve` and its like) are not for a client.
   - acl decides T-SQL as it decides its own SQL: a role without rights gets no table by `TSQL`, by `QUACK` or by `DROP`.
   - Clients (go-mssqldb, ODBC) reach the platform through the door. `LOAD tsql` before acl and after it is refused as a whole.
   - Not tried: Linux and Windows, hugr-node, a real platform.

The platform itself (`PolicyStore` behind `Open`, `Bind`, `Admit`) is duckdb-acl's work and its spec, after its v0.1.0.
