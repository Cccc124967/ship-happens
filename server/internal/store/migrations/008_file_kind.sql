-- Lightweight file kind classification (12 canonical categories) derived from
-- server-detected MIME + filename/extension. Existing rows are backfilled in Go
-- by internal/store during migration so rules match filetype.Classify exactly.
ALTER TABLE files ADD COLUMN kind TEXT NOT NULL DEFAULT 'other';
CREATE INDEX idx_files_owner_kind ON files(owner_id, kind, created_at DESC, id DESC);
CREATE INDEX idx_files_kind ON files(kind);

PRAGMA user_version = 8;
