#!/usr/bin/env python3
"""Exercise offline backup, restore, and integrity failure paths."""

import fcntl
import hashlib
from pathlib import Path
import sqlite3
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import dockbase_backup  # noqa: E402


class BackupTests(unittest.TestCase):
    def test_round_trip_locking_and_tamper_detection(self):
        with tempfile.TemporaryDirectory(prefix="dockbase-backup-test-") as directory:
            root = Path(directory)
            database = root / "source.sqlite"
            files = root / "files"
            files.mkdir()
            file_id = "a" * 32
            payload = b"backup file bytes\x00"
            (files / file_id).write_bytes(payload)
            with sqlite3.connect(database) as connection:
                connection.execute("CREATE TABLE _dockbase_files (id TEXT, byte_size INTEGER, sha256 TEXT)")
                connection.execute(
                    "INSERT INTO _dockbase_files VALUES (?, ?, ?)",
                    (file_id, len(payload), hashlib.sha256(payload).hexdigest()),
                )
            backup = root / "snapshot"
            lock = (root / "source.sqlite.lock").open("w")
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                with self.assertRaisesRegex(RuntimeError, "stop it first"):
                    dockbase_backup.backup(database, files, backup)
            finally:
                lock.close()
            dockbase_backup.backup(database, files, backup)
            self.assertTrue((backup / "dockbase.sqlite").is_file())
            with self.assertRaises(FileExistsError):
                dockbase_backup.backup(database, files, backup)
            restored_database = root / "restored.sqlite"
            restored_files = root / "restored-files"
            dockbase_backup.restore(backup, restored_database, restored_files)
            self.assertEqual((restored_files / file_id).read_bytes(), payload)
            with sqlite3.connect(restored_database) as connection:
                self.assertEqual(connection.execute("PRAGMA quick_check").fetchone(), ("ok",))
            with self.assertRaises(FileExistsError):
                dockbase_backup.restore(backup, restored_database, restored_files)
            (backup / "files" / file_id).write_bytes(b"tampered")
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                dockbase_backup.restore(backup, root / "other.sqlite", root / "other-files")

    def test_backup_rejects_corrupt_file_and_leaves_no_destination(self):
        with tempfile.TemporaryDirectory(prefix="dockbase-backup-corrupt-") as directory:
            root = Path(directory)
            database = root / "source.sqlite"
            files = root / "files"
            files.mkdir()
            file_id = "b" * 32
            (files / file_id).write_bytes(b"wrong")
            with sqlite3.connect(database) as connection:
                connection.execute("CREATE TABLE _dockbase_files (id TEXT, byte_size INTEGER, sha256 TEXT)")
                connection.execute(
                    "INSERT INTO _dockbase_files VALUES (?, ?, ?)",
                    (file_id, 5, hashlib.sha256(b"right").hexdigest()),
                )
            destination = root / "snapshot"
            with self.assertRaisesRegex(ValueError, "metadata integrity"):
                dockbase_backup.backup(database, files, destination)
            self.assertFalse(destination.exists())

    def test_audit_reports_and_cleans_only_orphans(self):
        with tempfile.TemporaryDirectory(prefix="dockbase-audit-test-") as directory:
            root = Path(directory)
            database = root / "source.sqlite"
            files = root / "files"
            files.mkdir()
            valid_id, missing_id, corrupt_id, orphan_id = (letter * 32 for letter in "abcd")
            (files / valid_id).write_bytes(b"valid")
            (files / corrupt_id).write_bytes(b"wrong")
            (files / orphan_id).write_bytes(b"orphan")
            temporary = f".tmp-{orphan_id}-1234"
            (files / temporary).write_bytes(b"partial")
            (files / "keep.txt").write_bytes(b"operator data")
            with sqlite3.connect(database) as connection:
                connection.execute("CREATE TABLE _dockbase_files (id TEXT, byte_size INTEGER, sha256 TEXT)")
                for file_id, payload in ((valid_id, b"valid"), (missing_id, b"missing"),
                                         (corrupt_id, b"right")):
                    connection.execute(
                        "INSERT INTO _dockbase_files VALUES (?, ?, ?)",
                        (file_id, len(payload), hashlib.sha256(payload).hexdigest()),
                    )
            report = dockbase_backup.audit_files(database, files)
            self.assertEqual(report["missing"], [missing_id])
            self.assertEqual(report["corrupt"], [corrupt_id])
            self.assertEqual(report["orphans"], [orphan_id])
            self.assertEqual(report["temporary"], [temporary])
            self.assertEqual(report["unexpected"], ["keep.txt"])
            self.assertEqual(report["removed"], [])
            cleaned = dockbase_backup.audit_files(database, files, delete_orphans=True)
            self.assertEqual(set(cleaned["removed"]), {orphan_id, temporary})
            self.assertTrue((files / valid_id).exists())
            self.assertTrue((files / "keep.txt").exists())
            self.assertFalse((files / orphan_id).exists())
            self.assertFalse((files / temporary).exists())


if __name__ == "__main__":
    unittest.main()
