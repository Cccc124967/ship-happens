-- Migration 011: optional anonymous publishing for public_posts.
-- Existing public posts default to named (anonymous = 0).

ALTER TABLE public_posts ADD COLUMN anonymous INTEGER NOT NULL DEFAULT 0 CHECK (anonymous IN (0, 1));

PRAGMA user_version = 11;
