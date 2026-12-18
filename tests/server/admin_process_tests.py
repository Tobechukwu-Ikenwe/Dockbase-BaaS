"""End-to-end admin bootstrap, authorization, CRUD, and restart regression."""

import json
import os
import pty
import select
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path


def request(base, path, method="GET", body=None, token=None):
    headers = {}
    if token:
        headers["Authorization"] = "Bearer " + token
    if body is not None:
        headers["Content-Type"] = "application/json"
    payload = None if body is None else json.dumps(body).encode()
    query = urllib.request.Request(base + path, data=payload, headers=headers, method=method)
    try:
        with urllib.request.urlopen(query, timeout=3) as response:
            return response.status, json.loads(response.read()) if response.readable() and response.status != 204 else {}
    except urllib.error.HTTPError as failure:
        return failure.code, json.loads(failure.read())


def bootstrap(executable, config):
    master, slave = pty.openpty()
    process = subprocess.Popen([str(executable), "--config", str(config),
                                "--bootstrap-admin", "admin@example.test"],
                               stdin=slave, stdout=subprocess.PIPE, stderr=slave)
    os.close(slave)
    try:
        prompt = b""
        until = time.monotonic() + 5
        while b"Admin password" not in prompt and time.monotonic() < until:
            readable, _, _ = select.select([master], [], [], 0.2)
            if readable:
                prompt += os.read(master, 4096)
        assert b"Admin password" in prompt, prompt
        os.write(master, b"very-secure-admin-password\n")
        output, _ = process.communicate(timeout=5)
        assert process.returncode == 0, output
    finally:
        os.close(master)
        if process.poll() is None:
            process.kill()
            process.wait()


def main():
    executable = Path(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix="dockbase-admin-") as temp:
        root = Path(temp)
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        config = root / "dockbase.toml"
        config.write_text(f'bind_address = "127.0.0.1"\nport = {port}\n'
                          f'database_path = "{root / "dockbase.sqlite"}"\n', encoding="utf-8")
        bootstrap(executable, config)
        base = f"http://127.0.0.1:{port}"

        def start():
            process = subprocess.Popen([str(executable), "--config", str(config)],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            for _ in range(100):
                try:
                    if request(base, "/healthz")[0] == 200:
                        return process
                except (urllib.error.URLError, TimeoutError):
                    time.sleep(0.03)
            process.kill()
            raise AssertionError("server did not start")

        process = start()
        try:
            assert request(base, "/api/auth/register", "POST", {
                "email": "open@example.test", "password": "very-secure-password"})[0] == 403
            with urllib.request.urlopen(base + "/admin", timeout=3) as page:
                assert page.status == 200 and b"Dockbase Admin" in page.read()
            status, login = request(base, "/api/auth/login", "POST", {
                "email": "admin@example.test", "password": "very-secure-admin-password"})
            assert status == 200, login
            admin = login["access_token"]
            assert request(base, "/api/auth/me", token=admin)[1]["is_admin"] is True
            status, created = request(base, "/api/admin/collections", "POST", {
                "name": "articles", "fields": [{"name": "title", "type": "text", "required": True}]}, admin)
            assert status == 201, created
            assert request(base, "/api/admin/collections", token=admin)[1]["items"][0]["name"] == "articles"
            status, user = request(base, "/api/admin/users", "POST", {
                "email": "user@example.test", "password": "very-secure-user-password"}, admin)
            assert status == 201, user
            status, login = request(base, "/api/auth/login", "POST", {
                "email": "user@example.test", "password": "very-secure-user-password"})
            assert status == 200, login
            ordinary = login["access_token"]
            assert request(base, "/api/admin/users", token=ordinary)[0] == 403
            assert request(base, "/api/admin/collections", "POST", {"name": "bad", "fields": []}, ordinary)[0] == 403
            assert request(base, "/api/collections/unknown/records", "POST", {}, ordinary)[0] == 404
            assert request(base, "/api/collections/articles/records", "POST", {"title": 3}, ordinary)[0] == 400
            status, record = request(base, "/api/collections/articles/records", "POST", {"title": "hello"}, ordinary)
            assert status == 201, record
            record_id = record["id"]
            assert request(base, f"/api/collections/articles/records/{record_id}")[0] == 401
            status, policy = request(base, "/api/admin/collections/articles", "PUT", {
                "fields": [{"name": "title", "type": "text", "required": True}],
                "read_rule": "public"}, admin)
            assert status == 200 and policy["read_rule"] == "public", policy
            assert request(base, f"/api/collections/articles/records/{record_id}")[0] == 200
            assert request(base, "/api/admin/collections/articles", "PUT", {
                "fields": [{"name": "title", "type": "text", "required": True}],
                "read_rule": "invalid"}, admin)[0] == 400
            assert request(base, f"/api/collections/articles/records/{record_id}", token=admin)[0] == 200
            assert request(base, "/api/collections/articles/records", token=admin)[1]["total"] == 1
            assert request(base, "/api/admin/collections/articles", "PUT", {"fields": []}, admin)[0] == 409
            assert request(base, f"/api/admin/users/{user['id']}", "DELETE", token=admin)[0] == 409
        finally:
            process.terminate()
            process.wait(timeout=5)
        process = start()
        try:
            assert request(base, f"/api/collections/articles/records/{record_id}")[0] == 200
            assert request(base, f"/api/collections/articles/records/{record_id}", token=admin)[0] == 200
            assert request(base, f"/api/collections/articles/records/{record_id}", "DELETE", token=admin)[0] == 200
            assert request(base, f"/api/admin/users/{user['id']}", "DELETE", token=admin)[0] == 200
            assert request(base, "/api/admin/collections/articles", "DELETE", token=admin)[0] == 200
        finally:
            process.terminate()
            process.wait(timeout=5)


if __name__ == "__main__":
    main()
