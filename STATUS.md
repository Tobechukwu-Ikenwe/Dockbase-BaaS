# Dockbase status

Dockbase is an independent C++20 Linux self-hosted backend using SQLite. The
local `dockbase` branch contains the extraction and product work. The GitHub
remote still uses its former repository name and has not been updated. See
the [product audit](docs/architecture/PRODUCT_AUDIT.md).

## Completed and verified this session

- SQLite migration v3 adds explicit admin identity. Local interactive CLI
  bootstraps the first admin; public registration defaults off.
- Protected APIs manage ordinary users and strict collections. Collections
  have stored owner/authenticated/public read rules. Admins can browse and
  edit all records; ordinary users retain owner-scoped writes.
- Embedded `/admin` dashboard connects login, collections, fields, read
  permission, records, and user operations to the APIs.
- End-to-end process test covers bootstrap, dashboard delivery, authorization,
  schema validation, collection policy changes, persistence across restart,
  and safe deletion constraints.
- Fresh Debug build in `/tmp/dockbase-build` passed. CTest: **48/48 passed**
  on 2026-12-17. UBSan build and CTest: **48/48 passed**. The dashboard
  JavaScript passed `node --check`; it has not yet been browser tested.

## Outstanding

Realtime, account recovery, additional admin management, field indexes,
schema evolution with existing records, and crash-atomic file/database backup
remain open. No production security or durability claim is made. See
[limitations](docs/limitations.md) and [deployment](docs/deployment.md).

The local Dockbase branch has not been pushed. No GitHub Actions run has
verified this repository state. Dockbase has no dependency on an external SQL
engine.
