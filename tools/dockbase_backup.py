#!/usr/bin/env python3
"""Offline Dockbase backup and restore. The server must not own the database lock."""

import argparse
import contextlib
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import stat
import sys
import tempfile


FILE_ID = re.compile(r"[0-9a-f]{32}\Z")
FORMAT = "dockbase-backup-v1"
TEMP_FILE = re.compile(r"\.tmp-[0-9a-f]{32}-[0-9]+\Z")


def digest(path: Path) -> str:
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(block)
    return hasher.hexdigest()


def sync_file(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def sync_directory(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


@contextlib.contextmanager
def database_lock(database: Path):
    lock_path = Path(str(database.resolve()) + ".lock")
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    descriptor = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC | os.O_NOFOLLOW, 0o600)
    try:
        if not stat.S_ISREG(os.fstat(descriptor).st_mode):
            raise ValueError("Database lock path is not a regular file")
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise RuntimeError("Dockbase server owns the database; stop it first") from error
        yield
    finally:
        os.close(descriptor)


def checked_file(path: Path) -> None:
    if not FILE_ID.fullmatch(path.name):
        raise ValueError(f"Invalid stored file ID: {path.name}")
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"Stored file is missing or is not a regular file: {path.name}")


def file_metadata(connection: sqlite3.Connection) -> dict[str, tuple[int, str]]:
    rows = connection.execute("SELECT id, byte_size, sha256 FROM _dockbase_files ORDER BY id").fetchall()
    if any(not isinstance(file_id, str) or not FILE_ID.fullmatch(file_id)
           or not isinstance(size, int) or size < 0
           or not isinstance(sha, str) or not re.fullmatch(r"[0-9a-f]{64}", sha)
           for file_id, size, sha in rows):
        raise ValueError("Database contains invalid stored file IDs")
    return {file_id: (size, sha) for file_id, size, sha in rows}


def backup(database: Path, files: Path, output: Path) -> None:
    database = database.absolute()
    files = files.absolute()
    output = output.absolute()
    if not database.is_file() or database.is_symlink():
        raise ValueError("Database must be an existing regular file")
    if not files.is_dir() or files.is_symlink():
        raise ValueError("File storage must be an existing directory")
    if output.exists() or output.is_symlink():
        raise FileExistsError(f"Backup destination already exists: {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    with database_lock(database):
        with tempfile.TemporaryDirectory(prefix=".dockbase-backup-", dir=output.parent) as stage:
            stage_path = Path(stage)
            (stage_path / "files").mkdir(mode=0o700)
            with sqlite3.connect(f"file:{database}?mode=ro", uri=True) as source:
                with sqlite3.connect(stage_path / "dockbase.sqlite") as target:
                    source.backup(target)
                    if target.execute("PRAGMA quick_check").fetchone() != ("ok",):
                        raise RuntimeError("SQLite backup failed integrity check")
                    metadata = file_metadata(target)
            hashes = {}
            for file_id, (size, expected_hash) in metadata.items():
                source_path = files / file_id
                checked_file(source_path)
                shutil.copyfile(source_path, stage_path / "files" / file_id, follow_symlinks=False)
                copied = stage_path / "files" / file_id
                hashes[file_id] = digest(copied)
                if copied.stat().st_size != size or hashes[file_id] != expected_hash:
                    raise ValueError(f"Stored file failed metadata integrity check: {file_id}")
            manifest = {"format": FORMAT, "database_sha256": digest(stage_path / "dockbase.sqlite"),
                        "files": hashes}
            (stage_path / "manifest.json").write_text(json.dumps(manifest, sort_keys=True) + "\n")
            os.chmod(stage_path / "dockbase.sqlite", 0o600)
            os.chmod(stage_path / "manifest.json", 0o600)
            for file_id in metadata:
                os.chmod(stage_path / "files" / file_id, 0o600)
                sync_file(stage_path / "files" / file_id)
            sync_file(stage_path / "dockbase.sqlite")
            sync_file(stage_path / "manifest.json")
            sync_directory(stage_path / "files")
            os.chmod(stage_path, 0o700)
            sync_directory(stage_path)
            stage_path.rename(output)
            sync_directory(output.parent)


def restore(source: Path, database: Path, files: Path) -> None:
    source = source.absolute()
    database = database.absolute()
    files = files.absolute()
    if not source.is_dir() or source.is_symlink():
        raise ValueError("Backup source must be a directory")
    if database.exists() or database.is_symlink() or files.exists() or files.is_symlink():
        raise FileExistsError("Restore destinations must not exist")
    manifest = json.loads((source / "manifest.json").read_text())
    if not isinstance(manifest, dict) or manifest.get("format") != FORMAT:
        raise ValueError("Unsupported Dockbase backup format")
    expected_files = manifest.get("files")
    if not isinstance(expected_files, dict) or any(
        not isinstance(name, str) or not FILE_ID.fullmatch(name)
        or not isinstance(value, str) or not re.fullmatch(r"[0-9a-f]{64}", value)
        for name, value in expected_files.items()
    ):
        raise ValueError("Invalid backup file manifest")
    snapshot = source / "dockbase.sqlite"
    if snapshot.is_symlink() or digest(snapshot) != manifest.get("database_sha256"):
        raise ValueError("Database backup checksum mismatch")
    with sqlite3.connect(f"file:{snapshot}?mode=ro", uri=True) as connection:
        if connection.execute("PRAGMA quick_check").fetchone() != ("ok",):
            raise ValueError("Database backup failed integrity check")
        metadata = file_metadata(connection)
        if set(metadata) != set(expected_files):
            raise ValueError("Backup file manifest does not match database")
    for file_id, expected in expected_files.items():
        path = source / "files" / file_id
        checked_file(path)
        if digest(path) != expected:
            raise ValueError(f"Stored file checksum mismatch: {file_id}")
        if path.stat().st_size != metadata[file_id][0] or expected != metadata[file_id][1]:
            raise ValueError(f"Stored file metadata mismatch: {file_id}")
    database.parent.mkdir(parents=True, exist_ok=True)
    files.parent.mkdir(parents=True, exist_ok=True)
    with database_lock(database):
        if database.exists() or files.exists():
            raise FileExistsError("Restore destinations must not exist")
        with tempfile.TemporaryDirectory(prefix=".dockbase-restore-", dir=files.parent) as stage:
            staged_files = Path(stage) / "files"
            staged_files.mkdir(mode=0o700)
            for file_id in expected_files:
                shutil.copyfile(source / "files" / file_id, staged_files / file_id)
                os.chmod(staged_files / file_id, 0o600)
                sync_file(staged_files / file_id)
            staged_database = Path(stage) / "dockbase.sqlite"
            shutil.copyfile(snapshot, staged_database)
            os.chmod(staged_database, 0o600)
            sync_file(staged_database)
            sync_directory(staged_files)
            staged_files.rename(files)
            sync_directory(files.parent)
            staged_database.rename(database)
            sync_directory(database.parent)


def audit_files(database: Path, files: Path, delete_orphans: bool = False) -> dict:
    database = database.absolute()
    files = files.absolute()
    if not database.is_file() or database.is_symlink():
        raise ValueError("Database must be an existing regular file")
    if not files.is_dir() or files.is_symlink():
        raise ValueError("File storage must be an existing directory")
    with database_lock(database):
        with sqlite3.connect(f"file:{database}?mode=ro", uri=True) as connection:
            metadata = file_metadata(connection)
        missing = []
        corrupt = []
        for file_id, (size, expected_hash) in metadata.items():
            path = files / file_id
            try:
                checked_file(path)
                if path.stat().st_size != size or digest(path) != expected_hash:
                    corrupt.append(file_id)
            except FileNotFoundError:
                missing.append(file_id)
            except (OSError, ValueError):
                corrupt.append(file_id)
        orphans = []
        temporary = []
        unexpected = []
        for path in files.iterdir():
            if path.name in metadata:
                continue
            if FILE_ID.fullmatch(path.name):
                orphans.append(path.name)
            elif TEMP_FILE.fullmatch(path.name):
                temporary.append(path.name)
            else:
                unexpected.append(path.name)
        orphans.sort()
        temporary.sort()
        unexpected.sort()
        removed = []
        if delete_orphans:
            for name in orphans + temporary:
                path = files / name
                if stat.S_ISDIR(path.lstat().st_mode):
                    unexpected.append(name)
                    continue
                path.unlink()
                removed.append(name)
            if removed:
                sync_directory(files)
        return {"missing": missing, "corrupt": corrupt, "orphans": orphans,
                "temporary": temporary, "unexpected": sorted(unexpected), "removed": removed}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("backup", "restore", "audit-files"):
        command = commands.add_parser(name)
        command.add_argument("--database", type=Path, required=True)
        command.add_argument("--files", type=Path, required=True)
        if name != "audit-files":
            command.add_argument("--output" if name == "backup" else "--source", type=Path,
                                 required=True)
        else:
            command.add_argument("--delete-orphans", action="store_true")
    args = parser.parse_args()
    if args.command == "backup":
        backup(args.database, args.files, args.output)
    elif args.command == "restore":
        restore(args.source, args.database, args.files)
    else:
        print(json.dumps(audit_files(args.database, args.files, args.delete_orphans), sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, sqlite3.Error) as error:
        print(f"dockbase-backup: {error}", file=sys.stderr)
        raise SystemExit(1) from None
