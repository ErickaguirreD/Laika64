-- Once (2026-12-24): the box art key (xb_art.cpp's: the game code, or X and the header CRC1) of the game each player
-- plays on its own, told by its pings, for the lobby's "playing now" (LAIKA 64's online Play tiles show its box).
ALTER TABLE users ADD COLUMN art TEXT NOT NULL DEFAULT '';
