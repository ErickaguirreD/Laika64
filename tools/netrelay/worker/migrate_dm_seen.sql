-- 2026-11-26: read receipts for direct messages. got: when the other console downloaded it, seen: when the other
-- opened the conversation (unix seconds; 0 not yet). Messages before this count as delivered (their time), not seen.
ALTER TABLE dm ADD COLUMN got INTEGER NOT NULL DEFAULT 0;
ALTER TABLE dm ADD COLUMN seen INTEGER NOT NULL DEFAULT 0;
UPDATE dm SET got = at;
