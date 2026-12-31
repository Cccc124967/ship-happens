-- Migration 013:
-- 1. Record original upload retention duration (seconds) on uploads and files
--    without backfilling legacy rows (NULL omits the JSON field for fallback).
-- 2. Support optional expiry timestamps on shared clipboard entries.

ALTER TABLE uploads ADD COLUMN upload_retention_seconds INTEGER;
ALTER TABLE files ADD COLUMN upload_retention_seconds INTEGER;

ALTER TABLE clipboard_entries ADD COLUMN expires_at INTEGER;
CREATE INDEX idx_clipboard_expires ON clipboard_entries(expires_at) WHERE expires_at IS NOT NULL;

PRAGMA user_version = 13;
