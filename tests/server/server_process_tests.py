#!/usr/bin/env python3
"""Exercise the complete standalone BaaS workflow and restart persistence."""

import json
import os
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path


def request(url, method="GET", body=None, token=None):
    headers = {}
    data = None
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode()
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=2) as response:
            return response.status, response.read().decode()
    except urllib.error.HTTPError as response:
        return response.code, response.read().decode()


def request_bytes(url, method="GET", body=None, token=None, content_type=None, file_name=None):
    headers = {}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    if content_type:
        headers["Content-Type"] = content_type
    if file_name:
        headers["X-File-Name"] = file_name
    req = urllib.request.Request(url, data=body, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=2) as response:
            return response.status, response.read(), response.headers
    except urllib.error.HTTPError as response:
        return response.code, response.read(), response.headers


def main():
    executable = Path(sys.argv[1]).resolve()
    backup_tool = Path(__file__).resolve().parents[2] / "tools" / "dockbase_backup.py"
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    with tempfile.TemporaryDirectory(prefix="dockbase-server-process-") as temporary:
        root = Path(temporary)
        database = root / "db" / "service.sqlite"
        files = root / "files"
        config = root / "server.toml"
        config.write_text(
            f'bind_address = "127.0.0.1"\nport = {port}\n'
            f'database_path = "{database}"\n'
            'allow_registration = true\n'
            f'file_storage_path = "{files}"\n'
            "max_file_bytes = 64\n",
            encoding="utf-8",
        )
        base = f"http://127.0.0.1:{port}"

        def start(config_path=config):
            return subprocess.Popen(
                [str(executable), "--config", str(config_path)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env={**os.environ, "DOCKBASE_PORT": str(port)},
            )

        def wait_healthy(process):
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                if process.poll() is not None:
                    stdout, stderr = process.communicate()
                    raise RuntimeError(f"server exited early: {stdout}\n{stderr}")
                try:
                    status, body = request(base + "/healthz")
                    if status == 200 and json.loads(body)["status"] == "ok":
                        return
                except (OSError, TimeoutError):
                    time.sleep(0.05)
            raise TimeoutError("server did not become healthy")

        first = start()
        try:
            wait_healthy(first)
            status, health = request(base + "/healthz")
            assert status == 200 and json.loads(health) == {"status": "ok"}, health

            status, malformed, _ = request_bytes(
                base + "/api/auth/register", "POST", b"{", content_type="application/json"
            )
            assert status == 400, malformed

            status, unauthenticated = request(
                base + "/api/collections/items/records", "POST", {"value": "blocked"}
            )
            assert status == 401, unauthenticated
            status, invalid_token = request(
                base + "/api/collections/items/records",
                "POST",
                {"value": "blocked"},
                "dockbase_invalid",
            )
            assert status == 401, invalid_token

            status, body = request(
                base + "/api/auth/register",
                "POST",
                {"email": "alice@example.com", "password": "very-secure-password"},
            )
            assert status == 201, body
            alice = json.loads(body)
            assert alice["token_type"] == "Bearer"
            token = alice["access_token"]

            status, login_body = request(
                base + "/api/auth/login",
                "POST",
                {"email": "alice@example.com", "password": "very-secure-password"},
            )
            assert status == 200, login_body
            token = json.loads(login_body)["access_token"]

            status, body = request(
                base + "/api/collections/items/records", "POST", {"value": "crud"}, token
            )
            assert status == 201, body
            crud_id = json.loads(body)["id"]
            status, body = request(
                base + f"/api/collections/items/records/{crud_id}", token=token
            )
            assert status == 200 and '"value":"crud"' in body, body
            status, body = request(
                base + f"/api/collections/items/records/{crud_id}",
                "PUT",
                {"value": "updated"},
                token,
            )
            assert status == 200 and '"value":"updated"' in body, body
            status, body = request(
                base + f"/api/collections/items/records/{crud_id}", token=token
            )
            assert status == 200 and '"value":"updated"' in body, body
            status, body = request(
                base + f"/api/collections/items/records/{crud_id}", "DELETE", token=token
            )
            assert status == 200 and json.loads(body)["deleted"] is True, body
            status, body = request(
                base + f"/api/collections/items/records/{crud_id}", token=token
            )
            assert status == 404, body

            status, body = request(
                base + "/api/collections/items/records", "POST", {"value": "persistent"}, token
            )
            assert status == 201, body
            record_id = json.loads(body)["id"]

            status, bob_body = request(
                base + "/api/auth/register",
                "POST",
                {"email": "bob@example.com", "password": "very-secure-password"},
            )
            assert status == 201, bob_body
            bob_token = json.loads(bob_body)["access_token"]
            status, body = request(
                base + f"/api/collections/items/records/{record_id}", token=bob_token
            )
            assert status == 404, body

            status, ephemeral_metadata, _ = request_bytes(
                base + "/api/files",
                "POST",
                b"delete me",
                token,
                "application/octet-stream",
                "temporary.bin",
            )
            assert status == 201, ephemeral_metadata.decode()
            ephemeral_id = json.loads(ephemeral_metadata)["id"]
            status, body = request(
                base + f"/api/files/{ephemeral_id}", "DELETE", token=token
            )
            assert status == 200 and json.loads(body)["deleted"] is True, body
            status, body, _ = request_bytes(
                base + f"/api/files/{ephemeral_id}", token=token
            )
            assert status == 404, body

            status, body = request(
                base + f"/api/collections/items/records/{record_id}",
                token=bob_token,
            )
            assert status == 404, body

            status, too_large, _ = request_bytes(
                base + "/api/files",
                "POST",
                b"x" * 65,
                token,
                "application/octet-stream",
                "too-large.bin",
            )
            assert status == 413, too_large

            status, file_metadata, _ = request_bytes(
                base + "/api/files",
                "POST",
                b"persistent file bytes\x00",
                token,
                "application/octet-stream",
                "restart.bin",
            )
            assert status == 201, file_metadata.decode()
            file_id = json.loads(file_metadata)["id"]
            assert json.loads(file_metadata)["size"] == len(b"persistent file bytes\x00")
            status, hidden_file, _ = request_bytes(
                base + f"/api/files/{file_id}", token=bob_token
            )
            assert status == 404, hidden_file
            backup_command = [sys.executable, str(backup_tool), "backup",
                              "--database", str(database), "--files", str(files),
                              "--output", str(root / "snapshot")]
            blocked_backup = subprocess.run(backup_command, capture_output=True, text=True)
            assert blocked_backup.returncode != 0 and "stop it first" in blocked_backup.stderr
            first.send_signal(signal.SIGINT)
            stdout, stderr = first.communicate(timeout=8)
            assert first.returncode == 0, f"shutdown failed: {stdout}\n{stderr}"
        finally:
            if first.poll() is None:
                first.kill()
                first.wait(timeout=5)

        audit_command = [sys.executable, str(backup_tool), "audit-files",
                         "--database", str(database), "--files", str(files)]
        audit = subprocess.run(audit_command, check=True, capture_output=True, text=True)
        assert not any(json.loads(audit.stdout).values()), audit.stdout
        orphan_id = "f" * 32
        (files / orphan_id).write_bytes(b"orphaned after a crash")
        audit = subprocess.run(audit_command, check=True, capture_output=True, text=True)
        assert json.loads(audit.stdout)["orphans"] == [orphan_id]
        cleaned = subprocess.run(audit_command + ["--delete-orphans"], check=True,
                                 capture_output=True, text=True)
        assert json.loads(cleaned.stdout)["removed"] == [orphan_id]
        assert not (files / orphan_id).exists()
        with sqlite3.connect(database) as connection:
            connection.execute(
                "INSERT INTO _dockbase_collections"
                "(id,name,fields_json,strict_schema,created_at_ms,updated_at_ms)"
                "VALUES(?,?,?,?,?,?)",
                ("articles", "articles",
                 '[{"name":"title","type":"text","required":true}]', 1, 1, 1),
            )
        subprocess.run(backup_command, check=True, capture_output=True, text=True)
        restored_database = root / "restored" / "service.sqlite"
        restored_files = root / "restored" / "files"
        subprocess.run(
            [sys.executable, str(backup_tool), "restore", "--source", str(root / "snapshot"),
             "--database", str(restored_database), "--files", str(restored_files)],
            check=True, capture_output=True, text=True,
        )
        restored_config = root / "restored.toml"
        restored_config.write_text(
            f'bind_address = "127.0.0.1"\nport = {port}\n'
            f'database_path = "{restored_database}"\n'
            'allow_registration = true\n'
            f'file_storage_path = "{restored_files}"\n'
            "max_file_bytes = 64\n", encoding="utf-8",
        )

        second = start()
        try:
            wait_healthy(second)
            status, profile = request(base + "/api/auth/me", token=token)
            assert status == 200 and json.loads(profile)["email"] == "alice@example.com"
            status, invalid_article = request(
                base + "/api/collections/articles/records", "POST", {"title": 7}, token
            )
            assert status == 400, invalid_article
            status, valid_article = request(
                base + "/api/collections/articles/records", "POST", {"title": "ok"}, token
            )
            assert status == 201, valid_article
            filter_value = urllib.parse.quote(json.dumps("ok"), safe="")
            status, filtered_articles = request(
                base + f"/api/collections/articles/records?filter_field=title&filter_value={filter_value}",
                token=token,
            )
            assert status == 200 and json.loads(filtered_articles)["total"] == 1
            status, bad_filter = request(
                base + "/api/collections/articles/records?filter_field=unknown&filter_value=1",
                token=token,
            )
            assert status == 400, bad_filter
            status, _ = request(base + "/api/collections/items/records", token=token)
            assert status == 200, "persisted bearer session did not survive restart"
            status, body = request(
                base + "/api/auth/login",
                "POST",
                {"email": "alice@example.com", "password": "very-secure-password"},
            )
            assert status == 200, body
            new_token = json.loads(body)["access_token"]
            status, body = request(
                base + f"/api/collections/items/records/{record_id}", token=new_token
            )
            assert status == 200 and '"value":"persistent"' in body, body
            status, file_contents, _ = request_bytes(
                base + f"/api/files/{file_id}", token=new_token
            )
            assert status == 200 and file_contents == b"persistent file bytes\x00", file_contents
            status, deleted_file, _ = request_bytes(
                base + f"/api/files/{file_id}", "DELETE", token=new_token
            )
            assert status == 200 and json.loads(deleted_file)["deleted"] is True, deleted_file
            status, missing_file, _ = request_bytes(
                base + f"/api/files/{file_id}", token=new_token
            )
            assert status == 404, missing_file
            second.send_signal(signal.SIGINT)
            stdout, stderr = second.communicate(timeout=8)
            assert second.returncode == 0, f"shutdown failed: {stdout}\n{stderr}"
        finally:
            if second.poll() is None:
                second.kill()
                second.wait(timeout=5)

        third = start(restored_config)
        try:
            wait_healthy(third)
            status, body = request(
                base + f"/api/collections/items/records/{record_id}", token=token
            )
            assert status == 200 and '"value":"persistent"' in body, body
            status, file_contents, _ = request_bytes(
                base + f"/api/files/{file_id}", token=token
            )
            assert status == 200 and file_contents == b"persistent file bytes\x00"
            third.send_signal(signal.SIGINT)
            stdout, stderr = third.communicate(timeout=8)
            assert third.returncode == 0, f"restored server shutdown failed: {stdout}\n{stderr}"
        finally:
            if third.poll() is None:
                third.kill()
                third.wait(timeout=5)

    print("standalone BaaS health/auth/CRUD/files/security/restart/backup workflow passed")


if __name__ == "__main__":
    main()
