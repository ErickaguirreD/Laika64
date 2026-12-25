-- 2026-12-23: what a player plays is a LAIKA 64 game (0) or an Xbox 360 one (1, told by LAIKA Launch's plugin):
-- the lists show its mark (LAIKA 64's cube, the 360's ring of light).
ALTER TABLE users ADD COLUMN plat INTEGER NOT NULL DEFAULT 0;
