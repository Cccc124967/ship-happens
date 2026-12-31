-- Directory names are metadata. Files and partial uploads remain stored by ID.
CREATE TABLE folders (
  id          TEXT PRIMARY KEY,
  owner_id    INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  parent_id   TEXT,
  name        TEXT NOT NULL,
  created_at  INTEGER NOT NULL,
  UNIQUE(owner_id, id),
  FOREIGN KEY (owner_id, parent_id) REFERENCES folders(owner_id, id) ON DELETE CASCADE
);
CREATE UNIQUE INDEX idx_folders_siblings ON folders(owner_id, coalesce(parent_id, ''), name);

ALTER TABLE uploads ADD COLUMN folder_id TEXT REFERENCES folders(id) ON DELETE SET NULL;
ALTER TABLE files ADD COLUMN folder_id TEXT REFERENCES folders(id) ON DELETE SET NULL;
CREATE INDEX idx_files_folder ON files(owner_id, folder_id, created_at DESC, id DESC);

PRAGMA user_version = 5;
