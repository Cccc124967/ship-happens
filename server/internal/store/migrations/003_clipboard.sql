-- 共享剪切板：同账号所有设备共享的文本条目，按时间倒序读取。
CREATE TABLE clipboard_entries (
  id         TEXT PRIMARY KEY,                -- 32 hex
  owner_id   INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  content    TEXT NOT NULL,
  created_at INTEGER NOT NULL
);
CREATE INDEX idx_clipboard_owner ON clipboard_entries(owner_id, created_at DESC);
PRAGMA user_version = 3;
