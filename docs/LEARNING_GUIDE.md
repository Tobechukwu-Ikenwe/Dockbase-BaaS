# Dockbase learning guide

Start with `ENGINEERING_GUIDE.md`, then follow the actual server request from
the route to storage:

1. Read `src/server/main.cpp` to understand startup, config loading, and
   shutdown.
2. Read `src/server/config.h` and `config/dockbase.example.toml`; trace how
   config values and `DOCKBASE_*` environment variables combine.
3. Read `src/server/http_api.cpp`; follow a registration and a record request
   into `RecordService`.
4. Read `src/server/service.cpp`; identify authentication, ownership, and
   request validation boundaries.
5. Read `src/server/crypto.cpp` and explain which cryptographic primitives
   come from OpenSSL.
6. Read `src/dockbase/sqlite_store.cpp`; find the migrations, prepared
   statements, and SQLite transaction boundaries.
7. Read `src/server/file_store.cpp`; explain why file bytes and SQLite
   metadata cannot commit atomically together.
8. Read `tests/server/server_process_tests.py`; trace startup, health,
   registration, auth, records, files, restart persistence, and shutdown as a
   client would experience them.

Build and run the suite before changing implementation behavior:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

For a concise module map and request path, continue with
[`ENGINEERING_GUIDE.md`](../ENGINEERING_GUIDE.md) and
[`BAAS_ARCHITECTURE.md`](architecture/BAAS_ARCHITECTURE.md). The old
`docs/LEARNING/` material is not part of the current Dockbase guide.
