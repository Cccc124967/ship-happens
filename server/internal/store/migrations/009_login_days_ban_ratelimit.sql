-- Distinguish temporary freeze vs ban while keeping status='frozen' so all
-- existing status='active' checks automatically block both.
ALTER TABLE users ADD COLUMN lock_kind TEXT NOT NULL DEFAULT '' CHECK (lock_kind IN ('', 'frozen', 'banned'));
UPDATE users SET lock_kind = 'frozen' WHERE status = 'frozen';

-- Cumulative distinct UTC active/login days.
ALTER TABLE users ADD COLUMN login_days INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN last_login_day TEXT NOT NULL DEFAULT '';

-- Per-user server-side bandwidth throttling in bytes/sec (0 = unlimited).
ALTER TABLE users ADD COLUMN upload_limit_bps INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN download_limit_bps INTEGER NOT NULL DEFAULT 0;

-- Backfill baseline login_days for existing accounts from last_login and transfer history.
UPDATE users SET
  login_days = MAX(
    CASE WHEN last_login IS NOT NULL THEN 1 ELSE 0 END,
    COALESCE((
      SELECT COUNT(DISTINCT strftime('%Y-%m-%d', t.at, 'unixepoch'))
      FROM transfers t WHERE t.user_id = users.id
    ), 0)
  ),
  last_login_day = CASE
    WHEN last_login IS NOT NULL THEN strftime('%Y-%m-%d', last_login, 'unixepoch')
    ELSE ''
  END;

PRAGMA user_version = 9;
