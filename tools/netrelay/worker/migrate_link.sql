-- 2026-12-09: LAIKA Launch linked to a LAIKA 64 account (/v1/linkcode, linkwait, linkok, linkself, devices, unlink).
-- devices: each LAIKA Launch linked, its own token (its hash) for the player; link_codes: the six-digit codes waiting
-- (ten minutes), the LAIKA Launch's secret to collect its token (its hash). Apply once:
--   npx wrangler d1 execute laika --remote --file migrate_link.sql
CREATE TABLE IF NOT EXISTS devices (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  user INTEGER NOT NULL,
  token TEXT NOT NULL,
  name TEXT NOT NULL DEFAULT '',
  created INTEGER NOT NULL,
  seen INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS devices_user ON devices (user);
CREATE TABLE IF NOT EXISTS link_codes (
  code TEXT PRIMARY KEY,
  wait TEXT NOT NULL,
  dev TEXT NOT NULL DEFAULT '',
  created INTEGER NOT NULL,
  place TEXT NOT NULL DEFAULT '',
  user INTEGER NOT NULL DEFAULT 0,
  token TEXT NOT NULL DEFAULT ''
);
CREATE TABLE IF NOT EXISTS link_fails (
  user INTEGER NOT NULL,
  at INTEGER NOT NULL
);
