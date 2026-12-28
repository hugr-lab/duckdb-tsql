# Embedding

For authors of DuckDB extensions. An extension can have tsql built in, and it can decide about the clients of the door.

## Building tsql in

`tsql_sources.cmake` names what to compile and link. An embedder checks out this repository with its submodule
`third_party/mssql-extension`, and has `openssl` and `simdutf` in its own `vcpkg.json`:

```cmake
set(TSQL_EMBEDDED ON)
include(<duckdb-tsql>/tsql_sources.cmake)
build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES} ${TSQL_SOURCES})
build_loadable_extension(${TARGET_NAME} ${PARAMETERS} ${EXTENSION_SOURCES} ${TSQL_SOURCES})
tsql_configure_targets(${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
```

Its `Load` registers everything, with [`tsql_embedding.hpp`](https://github.com/hugr-lab/duckdb-tsql/blob/main/src/include/tsql_embedding.hpp):

```cpp
if (duckdb::tsql::IsLoaded(loader.GetDatabaseInstance())) {
	throw duckdb::InvalidInputException("tsql is a part of this extension: do not load it beside it");
}
duckdb::tsql::Load(loader, platform); // null: tsql_login decides about the clients
```

One database takes tsql once: ask `IsLoaded` before you register anything of your own.

## A platform

A platform is a C++ object behind the header [`tds_platform.hpp`](https://github.com/hugr-lab/duckdb-tsql/blob/main/src/include/tds_platform.hpp).
With one the door checks no login itself. The platform

- gets the password or the token of each client, and opens a session or refuses. It may tell a front that the client belongs to other
  resource groups (error 50100 with their names) or that this node has no room (40501 with the state 2);
- is told of every DuckDB connection the door opens for that client, before anything runs on it;
- may name a database's `dbo`, and where a client gets a token;
- may refuse that a door starts: `tsql_serve` then ends with the platform's reason;
- may follow the files of a door's certificate and give the door the renewed one; otherwise the door does it itself;
- hears of a door that stopped;
- may put requests into a queue, and reads what each door and each request did;
- is told which request runs on which connection, so that it can hold a statement back once DuckDB has planned it, by the memory the plan needs, or refuse it;
- ends a session, and the door disconnects the client.

The contract passes no SQL text: a platform decides the statements that DuckDB has parsed. The details are in
[spec 002](https://github.com/hugr-lab/duckdb-tsql/blob/main/specs/002-tds-door/spec.md),
[010](https://github.com/hugr-lab/duckdb-tsql/blob/main/specs/010-memory/spec.md),
[011](https://github.com/hugr-lab/duckdb-tsql/blob/main/specs/011-platform-sign-in/spec.md),
[013](https://github.com/hugr-lab/duckdb-tsql/blob/main/specs/013-platform-runs/spec.md),
[014](https://github.com/hugr-lab/duckdb-tsql/blob/main/specs/014-certificates/spec.md) and
[015](https://github.com/hugr-lab/duckdb-tsql/blob/main/specs/015-sign-in-refusals/spec.md).

## License

Building tsql into a product that you offer commercially needs a commercial license ([info@hugr-lab.com](mailto:info@hugr-lab.com)), see the
[license](https://github.com/hugr-lab/duckdb-tsql/blob/main/LICENSE). duckdb-acl with tsql inside is free as long as its TDS server is not
used.
