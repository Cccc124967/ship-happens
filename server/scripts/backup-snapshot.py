#!/usr/bin/env python3
"""Stream a consistent SQLite snapshot and its completed files to stdout."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import sqlite3
import stat
import sys
import tarfile
import tempfile

ID = re.compile(r"[0-9a-f]{32}")


def file_path(data, file_id):
    if not ID.fullmatch(file_id):
        raise ValueError("invalid stored file ID")
    return data / "files" / file_id[:2] / file_id[2:4] / file_id


def check_database(db):
    if db.execute("PRAGMA integrity_check").fetchall() != [("ok",)]:
        raise RuntimeError("SQLite integrity check failed")
    if db.execute("PRAGMA foreign_key_check").fetchone() is not None:
        raise RuntimeError("SQLite foreign key check failed")


class HashedReader:
    def __init__(self, file):
        self.file = file
        self.digest = hashlib.sha256()

    def read(self, size):
        data = self.file.read(size)
        self.digest.update(data)
        return data


def add_file(archive, path, name, expected_size=None, expected_digest=None):
    with path.open("rb") as file:
        info = os.fstat(file.fileno())
        if not stat.S_ISREG(info.st_mode):
            raise RuntimeError("backup input is not a regular file")
        if expected_size is not None and info.st_size != expected_size:
            raise RuntimeError("stored file size does not match the database snapshot")
        entry = tarfile.TarInfo(name)
        entry.size = info.st_size
        entry.mode = 0o600
        entry.uid = entry.gid = 65532
        entry.mtime = int(info.st_mtime)
        reader = HashedReader(file)
        archive.addfile(entry, reader)
        if expected_digest is not None and reader.digest.digest() != expected_digest:
            raise RuntimeError("stored file hash does not match the database snapshot")


def stream(source, config):
    with tempfile.TemporaryDirectory() as work:
        snapshot = Path(work) / "transit.db"
        with sqlite3.connect(snapshot) as db:
            origin = sqlite3.connect((source / "transit.db").as_uri() + "?mode=ro", uri=True)
            try:
                origin.backup(db)
            finally:
                origin.close()
            db.execute("PRAGMA journal_mode=DELETE").fetchone()
            with db:
                # A restored database only contains completed uploads. Remove
                # reservations for partial uploads from the copy, never the source.
                db.execute("DELETE FROM uploads")
                db.execute("DELETE FROM deletion_queue")
                db.execute("""
                    UPDATE users SET used_bytes = COALESCE(
                        (SELECT SUM(size) FROM files WHERE owner_id = users.id), 0)
                """)
            check_database(db)
            with tarfile.open(mode="w|", fileobj=sys.stdout.buffer) as archive:
                add_file(archive, snapshot, "data/transit.db")
                add_file(archive, source / "preview.key", "data/preview.key")
                add_file(archive, config, "config.toml")
                for file_id, size, digest in db.execute("SELECT id, size, sha256 FROM files ORDER BY id"):
                    path = file_path(source, file_id)
                    add_file(archive, path, "data/" + path.relative_to(source).as_posix(), size, digest)


def verify(data):
    db = sqlite3.connect((data / "transit.db").as_uri() + "?mode=ro", uri=True)
    try:
        check_database(db)
        count = 0
        for file_id, size, digest in db.execute("SELECT id, size, sha256 FROM files"):
            with file_path(data, file_id).open("rb") as file:
                if os.fstat(file.fileno()).st_size != size or hashlib.file_digest(file, "sha256").digest() != digest:
                    raise RuntimeError("restored file does not match the database")
            count += 1
        print(f"SQLite and {count} completed files verified")
    finally:
        db.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("data", type=Path)
    parser.add_argument("config", type=Path, nargs="?")
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    if args.verify:
        verify(args.data.resolve())
    elif args.config:
        stream(args.data.resolve(), args.config)
    else:
        parser.error("a configuration path is required for a backup")
