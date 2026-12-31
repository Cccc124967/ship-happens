-- 上传会话要记住保留策略，才能在 finalize 时写入 files.expires_at。
ALTER TABLE uploads ADD COLUMN expires_at INTEGER;
PRAGMA user_version = 2;
