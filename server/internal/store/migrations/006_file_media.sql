-- On-demand media metadata extracted by ffprobe. Rows vanish automatically
-- when their file is deleted.
CREATE TABLE file_media (
  file_id   TEXT PRIMARY KEY REFERENCES files(id) ON DELETE CASCADE,
  payload   TEXT NOT NULL,
  probed_at INTEGER NOT NULL
);

PRAGMA user_version = 6;
