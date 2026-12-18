# Dockbase limitations

Dockbase is an experimental Linux self-hosted backend. The admin dashboard
supports collection, field, read-permission, record, and ordinary-user
management. Its browser interactions have not been exercised in an automated
browser; its API journeys have process-level integration coverage.

The first admin is created through the local interactive CLI. Additional admin
accounts, admin recovery, email verification, password reset, and device session
management are not available. Public signup is disabled by default. Once an
admin exists, unknown collections cannot be created through record writes.
Older databases may contain implicit collections with permissive schemas; an
admin can define fields for one only when it is empty.

Collections support typed fields and `owner`, `authenticated`, or `public`
read visibility. Writes remain owner-scoped, with admin override. There is no
per-record rule language or configurable write policy. The legacy config
`public_read_collections` allowlist still grants public reads and takes
precedence over a stored `owner` rule. A collection's fields can change only
while it contains no records. Record filters support one typed equality
condition and scan records; field sorting and field indexes are absent.
Realtime subscriptions, relationships, SDKs, and remote object storage are
not implemented.

SQLite stores users, sessions, records, collections, and file metadata using
WAL and `synchronous=FULL`. File bytes live separately on the local filesystem;
a crash between file and metadata changes can leave an orphan or missing file.
The offline backup/restore tool verifies SQLite and referenced file hashes and
refuses an active server, but is not a crash-atomic snapshot. File audit can
report missing, corrupt, and orphaned bytes and remove orphans explicitly; it
cannot recover missing or corrupt referenced bytes. Interrupted restore may
need manual cleanup. Power-loss durability has not been tested on target
hardware.

The server is single-process per database path with a POSIX sidecar lock.
Linux/POSIX, cpp-httplib, yyjson, OpenSSL 3, SQLite, and threads are required.
Windows, RTOS, bare-metal systems, external security review, sustained load,
and production operations have not been validated. Dockbase does not load or
migrate GenSQL snapshots or expose arbitrary SQL to HTTP clients.
