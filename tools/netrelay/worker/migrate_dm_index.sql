-- 2026-12-23: the conversations' unread counts by receiver and sender at once (was every message received, per conversation)
CREATE INDEX IF NOT EXISTS dm_to_from ON dm (to_id, from_id, seen);
