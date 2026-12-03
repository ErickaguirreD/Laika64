-- 2026-12-02: players suspended from the admin panel (admin.js): until when (0: not suspended), and why. Apply once:
--   npx wrangler d1 execute laika --remote --file migrate_banned.sql
ALTER TABLE users ADD COLUMN banned INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN ban_note TEXT NOT NULL DEFAULT '';
