# Dockbase product audit

This is the 2026-12-16 baseline assessment. Admin bootstrap, protected
management APIs, collection read rules, and an embedded dashboard were added
afterward; see [current status](../../STATUS.md).

Audit date: 2026-12-16. This is based on the current working tree, source review,
and a clean Debug build and CTest run in `/tmp/dockbase-build` (47/47 passing
after session renewal, account profile, password change, offline backup/restore,
lock hardening, and internal strict-schema validation were added).
The branch still has extensive uncommitted extraction work; the Git remote still
uses the former repository name. Existing `build/` caches contain obsolete paths.

## Working foundation

- The Linux C++20 HTTP process starts and stops on signals. Configuration is
  validated, loopback is the default, and non-loopback binding requires TLS.
- Account registration and login use salted scrypt verifiers. Random bearer
  tokens are stored only as SHA-256 digests, expire after 12 hours, and survive
  restarts. Logout invalidates a session.
- SQLite stores accounts, sessions, arbitrary JSON records, and file metadata.
  Prepared statements, transactions, foreign keys, WAL, and a single-process
  sidecar lock are present. Record operations are owner scoped.
- File bytes use opaque IDs, restrictive permissions, size limits, no-follow
  opens, checksums on read, and ownership checks through metadata.
- Tests cover these paths, selected validation failures, and process restart.

## Partial or unreliable

- Collection rows are created implicitly by record insertion. A version 2
  migration and internal strict-schema validation now use `fields_json`, but
  no protected collection-management API is exposed. Collection type and rule
  columns remain unused.
- Record lists support bounded limit and offset, a scoped total, and indexed
  creation-time sort. Strict collections support one typed scalar equality
  filter, but it scans records. Field sorting and field indexes remain absent.
  Legacy documents remain arbitrary JSON objects.
- Anonymous collection reads are configured in a flat file, not managed through
  the collection model. There is no per-operation permission model.
- File bytes and SQLite metadata are separate resources. Compensating cleanup
  exists for selected failures. The offline audit command can identify missing
  or corrupt files and remove orphans, but cannot reconstruct lost bytes.
- Health reports a pending cleanup flag; the offline audit offers the operator
  a separate inspection and cleanup path after stopping the server.
- CI targets the new CMake build, but no remote run has verified this extraction.
  Local build caches from the directory rename cannot run tests without a fresh
  configure.

## Missing for the requested product

- Protected admin identity, first-admin bootstrap, user management, collection
  creation and editing, field validation, schema evolution, collection access
  rules, and generated API discovery. Atomic session renewal is now implemented.
- A Dockbase admin dashboard. The former tracked Python SQL-engine demo was
  removed from Dockbase during this audit; it was not a frontend for the server.
- Realtime subscriptions or event delivery, automatic orphan reconciliation,
  verified host deployment, and frontend workflow tests. An offline backup/restore tool and
  process-level round trip are now present, with the limits in
  `docs/limitations.md`.

## Security and integrity priorities

1. Establish an admin bootstrap and permission model before exposing collection
   management or user administration. Open registration must never grant admin.
2. Stop implicit collection creation once protected collection management exists;
   otherwise arbitrary clients can create public API namespaces.
3. Validate record JSON against versioned collection fields at the service
   boundary, and handle schema changes without silently invalidating data.
4. Add field indexes and test filtered-query cost under realistic data volumes.
   Define subscription authorization before adding realtime event delivery.
5. Add automatic recovery or an operator workflow for missing bytes. Offline
   orphan cleanup is implemented, but crash and power-loss guarantees remain
   unverified after process-level tests.

The existing tests establish a useful baseline, not production readiness.
No external security review, load test, or target-filesystem power-loss test has
been performed.
