-- 2026-12-23: the Xbox 360 games' ranking (/v1/played360, /v1/top360): the minutes of each Xbox 360 game by week (week,
-- title ID, player), sent by LAIKA Launch from what its plugin measured; each title's name as LAUNCH's library has it.
-- The rankings are kept in top_cache ("x3" + w/a + g/p) for half an hour.
CREATE TABLE IF NOT EXISTS x360_week (week INTEGER NOT NULL, title TEXT NOT NULL, user INTEGER NOT NULL, minutes INTEGER NOT NULL,
    PRIMARY KEY (week, title, user));
CREATE INDEX IF NOT EXISTS x360_week_user ON x360_week (user, week);
CREATE TABLE IF NOT EXISTS x360_names (title TEXT PRIMARY KEY, name TEXT NOT NULL);
