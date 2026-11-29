-- 2026-11-28: the players who came each day (daily), days at UTC-7. Filled from here on by the pings and the
-- registrations; today and yesterday filled from what users still says (yesterday: only those last seen or
-- registered then - the ones who came back today are not known for it).
CREATE TABLE IF NOT EXISTS daily (day INTEGER NOT NULL, user INTEGER NOT NULL, PRIMARY KEY (day, user));
INSERT OR IGNORE INTO daily (day, user)
  SELECT (seen - 25200) / 86400, id FROM users WHERE (seen - 25200) / 86400 >= (strftime('%s','now') - 25200) / 86400 - 1;
INSERT OR IGNORE INTO daily (day, user)
  SELECT (created - 25200) / 86400, id FROM users WHERE (created - 25200) / 86400 >= (strftime('%s','now') - 25200) / 86400 - 1;
