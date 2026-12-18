# Linux service deployment

Dockbase runs as one process per SQLite database. This example installs the
binary under `/usr/local/bin` and stores private data under `/var/lib/dockbase`.
It assumes a Linux host with systemd, the build prerequisites in `README.md`,
and a TLS certificate and key readable by the `dockbase` service account for
any non-loopback bind. Review `docs/limitations.md` before exposing the service.

Build and install the current source:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDOCKBASE_BUILD_TESTS=ON
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
sudo cmake --install build --prefix /usr/local
```

Create a private account and directories. On systems without `useradd`, use
the equivalent local account-management command.

```sh
sudo useradd --system --home-dir /var/lib/dockbase --shell /usr/sbin/nologin dockbase
sudo install -d -o dockbase -g dockbase -m 0700 /var/lib/dockbase
sudo install -d -o root -g dockbase -m 0750 /etc/dockbase
sudo install -m 0640 -o root -g dockbase config/dockbase.example.toml /etc/dockbase/dockbase.toml
```

Edit `/etc/dockbase/dockbase.toml` so `database_path` is
`/var/lib/dockbase/dockbase.sqlite` and `file_storage_path` is
`/var/lib/dockbase/files`. Keep the default loopback bind for local use. For a
remote listener, set a non-loopback address and configure `tls_certificate`
and `tls_private_key` to paths the service can read. Do not put tokens or
passwords in the config or environment file.

Before starting the service, create the first admin interactively as the
service account:

```sh
sudo -u dockbase /usr/local/bin/dockbase-server \
  --config /etc/dockbase/dockbase.toml --bootstrap-admin admin@example.com
```

The command prompts for a password on the terminal. Public registration is
disabled by default. After startup, open `/admin` on the configured host.

Install and start the unit:

```sh
sudo install -m 0644 deploy/dockbase.service /etc/systemd/system/dockbase.service
sudo systemctl daemon-reload
sudo systemctl enable --now dockbase
sudo systemctl status dockbase
curl http://127.0.0.1:8787/healthz
```

For remote TLS, use `https://` and the configured host in the health request.
Use `journalctl -u dockbase` for startup errors. Stop the service before using
the offline backup, restore, or file-audit commands in `README.md`. The example
unit restricts writes to `/var/lib/dockbase`; place TLS files and any optional
environment file where the service can read them without making them writable.

This is a deployment example, not evidence of production security or tested
power-loss durability.
