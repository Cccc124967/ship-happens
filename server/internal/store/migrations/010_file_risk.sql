-- Spoofing / mismatch / double-extension risk flag derived from magic-byte
-- sniffing vs filename. Empty string means normal; risky files are blocked
-- from automatic thumbnailing, ffprobe, and inline preview.
ALTER TABLE files ADD COLUMN risk TEXT NOT NULL DEFAULT '';
CREATE INDEX idx_files_risk ON files(risk) WHERE risk <> '';

PRAGMA user_version = 10;
