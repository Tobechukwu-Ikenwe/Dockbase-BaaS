# Dockbase

Dockbase is a self-hosted backend for small applications. One Linux server
provides a SQLite-backed database, user authentication, local file storage,
REST APIs, and an admin dashboard. It is an independent C++20 project inspired
by the simple setup of [PocketBase](https://pocketbase.io/).

## What it includes

- **Collections and records:** define typed fields, then create, list, filter,
  update, and delete JSON records through generated REST routes.
- **Users and access:** interactive first-admin setup, password login, expiring
  bearer sessions, owner-scoped writes, and collection read rules for owners,
  signed-in users, or everyone. Public signup is disabled by default.
- **File storage:** upload, download, and delete owner-scoped files with size
  limits and integrity checks.
- **Admin dashboard:** manage collections, fields, read permissions, records,
  and ordinary users at `/admin`.
- **Operations:** SQLite migrations, health checks, TLS support, an offline
  verified backup tool, and a systemd deployment example.

Dockbase is experimental. Realtime subscriptions, account recovery, field
indexes, and online backups are not implemented. Read the
[current limitations](docs/limitations.md) before exposing it to untrusted
traffic.

## Quick start

**Requirements:** Linux, CMake 3.25+, a C++20 compiler, SQLite 3 development
files, and OpenSSL 3 development files. The first CMake configure downloads
pinned cpp-httplib, yyjson, and GoogleTest sources.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
cp config/dockbase.example.toml config/dockbase.toml
./build/dockbase-server --config config/dockbase.toml --bootstrap-admin admin@example.com
./build/dockbase-server --config config/dockbase.toml
```

The bootstrap command prompts for a password of 12–128 bytes. It works only
while the database has no admin. Open **http://127.0.0.1:8787/admin** and sign
in. The default listener is local only; the example config stores data under
`./data/`. Paths are relative to the server's working directory. Stop the
server with Ctrl+C.

The dashboard is the easiest way to create a collection and define fields.
For example, create `notes` with a required `title` text field and an optional
`body` text field. Choose who can read its records. Writes remain limited to
the record owner and admins.

## Use the API

Log in with the admin account and save its token:

```sh
curl -sS http://127.0.0.1:8787/api/auth/login \
  -H 'Content-Type: application/json' \
  -d '{"email":"admin@example.com","password":"your-admin-password"}'

TOKEN='<access_token from response>'
```

Create the example collection through the API, or use the dashboard:

```sh
curl -sS http://127.0.0.1:8787/api/admin/collections \
  -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
  -d '{"name":"notes","fields":[{"name":"title","type":"text","required":true},{"name":"body","type":"text","required":false}],"read_rule":"owner"}'
```

Field types are `text`, `integer`, `number`, `boolean`, and `json`. Read rules
are `owner`, `authenticated`, and `public`. Admins can list collections with
`GET /api/admin/collections`, update fields or the read rule with
`PUT /api/admin/collections/<name>`, and delete an empty collection with
`DELETE /api/admin/collections/<name>`. Field definitions can change only
while a collection is empty.

Create and list records:

```sh
curl -sS http://127.0.0.1:8787/api/collections/notes/records \
  -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
  -d '{"title":"First note","body":"Hello Dockbase"}'

curl -sS 'http://127.0.0.1:8787/api/collections/notes/records?limit=20&sort=-created_at' \
  -H "Authorization: Bearer $TOKEN"
```

Use `/api/collections/notes/records/<id>` with `GET`, `PUT`, or `DELETE` to
manage one record. Lists support `limit` (1–100), `offset`, creation-time
sorting, and one typed equality filter using `filter_field` and a URL-encoded
JSON scalar in `filter_value`. Responses include `items`, `total`, `limit`,
`offset`, and `sort`. Errors use an `error` object with a `code` and `message`.

Admins can create ordinary users with `POST /api/admin/users` using `email`
and `password`; list them with `GET /api/admin/users`. Set
`allow_registration = true` in the config only if applications should be able
to call `POST /api/auth/register` themselves. Users can call
`GET /api/auth/me`, `POST /api/auth/renew`, `POST /api/auth/logout`, and
`POST /api/auth/password`. Renewal rotates the bearer token; password changes
revoke prior sessions.

Upload raw file bytes and save the returned file ID:

```sh
curl -sS http://127.0.0.1:8787/api/files \
  -H "Authorization: Bearer $TOKEN" \
  -H 'X-File-Name: report.pdf' -H 'Content-Type: application/pdf' \
  --data-binary @report.pdf

curl --fail 'http://127.0.0.1:8787/api/files/<file-id>' \
  -H "Authorization: Bearer $TOKEN" -o downloaded-report.pdf
```

`DELETE /api/files/<file-id>` removes a file. Private records and files owned
by someone else return 404. The API does not expose arbitrary SQL.

## Configure and deploy

The [example config](config/dockbase.example.toml) documents bind address,
port, database and file paths, request and file limits, signup, CORS, and TLS.
The same keys accept `DOCKBASE_` environment overrides. Non-loopback binds
require a TLS certificate and key. Keep local config, database files, and
backups private; they are excluded from Git.

`GET /healthz` reports service health. For a Linux host service, follow the
[deployment guide](docs/deployment.md). To back up a stopped instance:

```sh
python3 tools/dockbase_backup.py backup \
  --database ./data/dockbase.sqlite --files ./data/files --output ./backup
```

The backup tool also provides `restore` and `audit-files`. See its options
with `python3 tools/dockbase_backup.py --help`. File bytes and SQLite metadata
live in separate resources; the tool is not a crash-atomic online snapshot.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DDOCKBASE_BUILD_TESTS=ON
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

The [status report](STATUS.md) records verified results and open work. The
[architecture notes](docs/architecture/BAAS_ARCHITECTURE.md) describe the
HTTP service, SQLite store, auth, and file modules. Dockbase does not depend
on another SQL engine.
