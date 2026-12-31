-- Account roles, lifetime statistics, audit actors, and non-secret invite IDs.
ALTER TABLE users ADD COLUMN role TEXT NOT NULL DEFAULT 'user' CHECK (role IN ('user','admin'));
ALTER TABLE users ADD COLUMN upload_count INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN upload_bytes INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN download_count INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN download_bytes INTEGER NOT NULL DEFAULT 0;

-- Backfill baseline lifetime stats for existing accounts from surviving files & transfers.
UPDATE users SET
  upload_count = COALESCE((SELECT COUNT(*) FROM files f WHERE f.owner_id = users.id), 0),
  upload_bytes = COALESCE((SELECT SUM(f.size) FROM files f WHERE f.owner_id = users.id), 0),
  download_count = COALESCE((
    SELECT COUNT(*) FROM transfers t
    WHERE t.user_id = users.id AND t.kind IN ('download','public','pickup') AND t.result = 'done'
  ), 0),
  download_bytes = COALESCE((
    SELECT SUM(t.actual) FROM transfers t
    WHERE t.user_id = users.id AND t.kind IN ('download','public','pickup','preview') AND t.result = 'done'
  ), 0);

-- Track which operator (root or admin:<username>) ran each audited action.
ALTER TABLE root_audit ADD COLUMN actor TEXT NOT NULL DEFAULT 'root';
CREATE INDEX idx_root_audit_at ON root_audit(at DESC, id DESC);

-- Independent non-secret identifier for one-time codes so admins can list/revoke invites
-- without exposing any bits of code_hash.
ALTER TABLE onetime_codes ADD COLUMN id TEXT;
UPDATE onetime_codes SET id = lower(hex(randomblob(16))) WHERE id IS NULL;
CREATE UNIQUE INDEX idx_onetime_codes_id ON onetime_codes(id);

PRAGMA user_version = 7;
