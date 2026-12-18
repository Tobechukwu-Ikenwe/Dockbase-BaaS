# Dockbase Engineering Guide

Dockbase is the complete backend product in this repository. It is a C++20
Linux service inspired by PocketBase's simple self-hosted experience. Its
HTTP server, application services, SQLite persistence, local file storage,
tests, and configuration are separate modules.

## Request architecture

```text
Frontend / client
  → HTTP routes (`src/server/http_api.cpp`)
  → validation, authentication, ownership checks (`src/server/service.cpp`)
  → SQLite statements and transactions (`src/dockbase/sqlite_store.cpp`)
  → SQLite database

File bytes: HTTP route → RecordService → POSIX FileStore → local files
```

`src/server/main.cpp` loads the config, opens the service, binds the HTTP
listener, and waits for a shutdown signal. `src/server/config.cpp` validates
the flat configuration and `DOCKBASE_*` environment overrides.

## Implemented functionality

- Interactive first-admin bootstrap, optional public registration, login/logout
  with scrypt password verification and
  persisted opaque bearer-token sessions.
- Admin-managed collections with typed fields and owner/authenticated/public
  read rules. Record writes are owner-scoped; admins can manage all records.
- Embedded `/admin` dashboard for users, collections, fields, and records.
- Owner-scoped file upload/download/deletion using random storage IDs and
  integrity metadata.
- Health checks, CORS, request/file limits, authentication rate limiting,
  TLS requirements for non-loopback binds, and graceful shutdown.

Dockbase does not currently provide per-record rule expressions, realtime,
SDKs, password recovery, email verification, or remote object storage.

## Persistence boundaries

`dockbase::SqliteStore` owns users, sessions, record documents, file metadata,
and internal schema migrations. It uses SQLite WAL and FULL synchronous mode.
File bytes are stored separately in the local filesystem, so a crash can
leave the filesystem and metadata inconsistent. There is no cross-resource
transaction. The offline audit tool can identify missing or corrupt referenced
files and remove orphaned file bytes only when explicitly requested.

Dockbase accepts structured JSON API operations and does not expose arbitrary SQL.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
cp config/dockbase.example.toml config/dockbase.toml
./build/dockbase-server --config config/dockbase.toml --bootstrap-admin admin@example.com
./build/dockbase-server --config config/dockbase.toml
```

The tested target is Linux. See `README.md`, `docs/architecture/BAAS_ARCHITECTURE.md`,
`docs/limitations.md`, and `STATUS.md` for setup, implementation details,
known limitations, and current test evidence.
