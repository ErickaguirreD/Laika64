-- A room for consoles on a cable only (index.js Room: a Wi-Fi console is refused "lan"), shown in the rooms' list.
ALTER TABLE rooms ADD COLUMN lan INTEGER NOT NULL DEFAULT 0;
