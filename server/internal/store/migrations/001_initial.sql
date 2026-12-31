-- 账号
CREATE TABLE users (
  id          INTEGER PRIMARY KEY,
  username    TEXT NOT NULL COLLATE NOCASE UNIQUE,
  username_key TEXT NOT NULL UNIQUE,
  pw_hash     TEXT NOT NULL,                 -- Argon2id PHC
  status      TEXT NOT NULL DEFAULT 'active' CHECK (status IN ('active','frozen')),
  frozen_at   INTEGER,
  frozen_reason TEXT,
  quota_bytes INTEGER NOT NULL,
  used_bytes  INTEGER NOT NULL DEFAULT 0,
  created_at  INTEGER NOT NULL,
  last_login  INTEGER
);

-- 会话：只存令牌哈希
CREATE TABLE sessions (
  token_hash BLOB PRIMARY KEY,
  id TEXT NOT NULL UNIQUE,
  user_id    INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  created_at INTEGER NOT NULL,
  expires_at INTEGER NOT NULL,
  last_seen  INTEGER
);
CREATE INDEX idx_sessions_user ON sessions(user_id);

-- 一次性码：邀请 / 重置
CREATE TABLE onetime_codes (
  code_hash  BLOB PRIMARY KEY,
  kind       TEXT NOT NULL CHECK (kind IN ('invite','reset')),
  user_id    INTEGER REFERENCES users(id) ON DELETE CASCADE,  -- reset 时指向账号
  created_at INTEGER NOT NULL,
  expires_at INTEGER NOT NULL,
  used_at    INTEGER
);

-- 文件本体
CREATE TABLE files (
  id           TEXT PRIMARY KEY,              -- 32 hex
  owner_id     INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  name         TEXT NOT NULL,
  size         INTEGER NOT NULL,
  sha256       BLOB NOT NULL,
  content_type TEXT NOT NULL,                 -- 服务端探测
  expires_at   INTEGER,                       -- NULL = 持久
  created_at   INTEGER NOT NULL,
  updated_at   INTEGER NOT NULL
);
CREATE INDEX idx_files_owner ON files(owner_id);
CREATE INDEX idx_files_expires ON files(expires_at) WHERE expires_at IS NOT NULL;

-- 上传中（tus）
CREATE TABLE uploads (
  id            TEXT PRIMARY KEY,
  owner_id      INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  name          TEXT NOT NULL,
  declared_size INTEGER NOT NULL,
  received      INTEGER NOT NULL DEFAULT 0,
  created_at    INTEGER NOT NULL,
  last_active   INTEGER NOT NULL
);
CREATE INDEX idx_uploads_owner ON uploads(owner_id);
CREATE INDEX idx_uploads_active ON uploads(last_active);

-- 公开区指针
CREATE TABLE public_posts (
  file_id      TEXT PRIMARY KEY REFERENCES files(id) ON DELETE CASCADE,
  published_at INTEGER NOT NULL
);
CREATE INDEX idx_public_time ON public_posts(published_at);

-- 取件指针
CREATE TABLE shares (
  id           INTEGER PRIMARY KEY,
  token        TEXT NOT NULL UNIQUE,
  file_id      TEXT NOT NULL REFERENCES files(id) ON DELETE CASCADE,
  code_hash    BLOB,                          -- NULL = 无取件码
  created_at   INTEGER NOT NULL,
  expires_at   INTEGER NOT NULL,
  revoked_at   INTEGER,
  fail_count   INTEGER NOT NULL DEFAULT 0,
  locked_until INTEGER,
  CHECK (expires_at <= created_at + 2592000)
);
CREATE INDEX idx_shares_file ON shares(file_id);

-- 已解锁的账号
CREATE TABLE share_unlocks (
  share_id    INTEGER NOT NULL REFERENCES shares(id) ON DELETE CASCADE,
  user_id     INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  unlocked_at INTEGER NOT NULL,
  PRIMARY KEY (share_id, user_id)
);

-- 流水：只增不改；不加外键
CREATE TABLE transfers (
  id          INTEGER PRIMARY KEY,
  at          INTEGER NOT NULL,
  user_id     INTEGER,
  ip          TEXT NOT NULL,
  ip_key      TEXT NOT NULL,
  kind        TEXT NOT NULL,                  -- upload/download/public/pickup/preview
  file_id     TEXT,
  file_name   TEXT,
  declared    INTEGER,
  actual      INTEGER NOT NULL,
  duration_ms INTEGER NOT NULL,
  result      TEXT NOT NULL,                  -- done/aborted/rejected
  reason      TEXT
);
CREATE INDEX idx_transfers_at ON transfers(at);
CREATE INDEX idx_transfers_user ON transfers(user_id, at);
CREATE INDEX idx_transfers_ip ON transfers(ip_key, at);

-- IP 撞击与封禁
CREATE TABLE ip_strikes (
  ip_key       TEXT PRIMARY KEY,
  strikes      INTEGER NOT NULL,
  last_strike  INTEGER NOT NULL,
  banned_until INTEGER,
  last_reason  TEXT
);

-- root 审计
CREATE TABLE root_audit (
  id     INTEGER PRIMARY KEY,
  at     INTEGER NOT NULL,
  action TEXT NOT NULL,
  target TEXT NOT NULL,
  reason TEXT NOT NULL,
  result TEXT NOT NULL
);

-- 用户通知（只由 root 操作产生）
CREATE TABLE notices (
  id      INTEGER PRIMARY KEY,
  user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  at      INTEGER NOT NULL,
  message TEXT NOT NULL,
  read_at INTEGER
);
CREATE INDEX idx_notices_unread ON notices(user_id) WHERE read_at IS NULL;

-- 磁盘删除队列
CREATE TABLE deletion_queue (
  file_id     TEXT PRIMARY KEY,
  enqueued_at INTEGER NOT NULL,
  reason      TEXT NOT NULL
);
PRAGMA user_version = 1;
