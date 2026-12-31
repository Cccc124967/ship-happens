-- Migration 012: soft revocation timestamps for one-time codes (invite & reset)
-- and descending pagination index on (created_at, kind, id).

ALTER TABLE onetime_codes ADD COLUMN revoked_at INTEGER;
CREATE INDEX idx_onetime_codes_order ON onetime_codes(created_at DESC, kind DESC, id DESC);

PRAGMA user_version = 12;
