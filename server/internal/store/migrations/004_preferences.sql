-- 账号级偏好：是否显示并生成文件封面（隐私开关，默认开启）。
ALTER TABLE users ADD COLUMN thumbnails INTEGER NOT NULL DEFAULT 1;
PRAGMA user_version = 4;
