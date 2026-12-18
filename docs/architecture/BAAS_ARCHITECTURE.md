# Dockbase architecture

Dockbase runs as one Linux process. The `dockbase-server` executable owns a
SQLite database and a local file directory. Its HTTP routes expose auth,
collection, record, file, and admin operations. No arbitrary SQL is accepted
from clients.

```text
Browser or API client
  → HTTP routes (`src/server/http_api.cpp`)
  → service and authorization (`src/server/service.cpp`)
  → SQLite store (`src/dockbase/sqlite_store.cpp`)
  → SQLite database

File request
  → service → local file store (`src/server/file_store.cpp`)
            → SQLite metadata
```

## Modules

| Module | Responsibility |
| --- | --- |
| `src/server/main.cpp` | CLI bootstrap, config loading, listener lifecycle, signals |
| `src/server/config.*` | Config and environment validation |
| `src/server/http_api.*` | Routes, request parsing, status and JSON responses |
| `src/server/admin_ui.h` | Embedded admin dashboard |
| `src/server/service.*` | Authentication, authorization, validation, workflows |
| `src/server/schema.*` | Typed collection field and record validation |
| `src/server/crypto.*` | Password verifiers, random tokens and IDs, hashes |
| `src/server/file_store.*` | Safe local file operations |
| `src/dockbase/sqlite_store.*` | Prepared SQL statements, transactions, migrations |

The store enables foreign keys, WAL, `synchronous=FULL`, a busy timeout, and
`trusted_schema=OFF`. Migrations establish users, sessions, collections,
records, files, strict schemas, and admin identity. A sidecar lock prevents two
Dockbase processes from opening one database path. User passwords use salted
scrypt verifiers. Random bearer tokens expire after 12 hours; only token
digests are stored. Password changes revoke prior sessions.

Admin creation is a local interactive CLI operation. Public signup defaults
off. Admin routes require a valid admin session. Ordinary users own their
record writes and files; admins can manage all records. Collection read rules
permit owners, all authenticated users, or everyone. A legacy config allowlist
can also make named collections public. Field definitions are validated at the
service boundary and cannot change while records exist.

File bytes and SQLite metadata are separate resources. A failed metadata
write attempts to remove its file, and an offline audit can find orphaned or
missing bytes. There is no cross-resource transaction or power-loss guarantee
for the pair. The offline backup tool copies and verifies both while the server
is stopped. See [limitations](../limitations.md) for unresolved boundaries.
