// LAIKA 64 - the online server's admin panel: /admin is the page (admin.html), /admin/api/<cmd> what it asks
// (POST, a JSON body, a JSON answer), with the key the worker keeps as a secret:
//     npx wrangler secret put ADMIN_KEY
// sent by the page as the header x-admin-key. Without that secret the panel stays shut.
//
//   summary                       online now, rooms, registrations, players each day, games most played this week
//   users {q, filter, offset}     a page of players (filter: all, online, banned, new)
//   user {id}                     one player: games, friends, chat lines, rooms
//   rename {id, tag}              its gamertag; the old one held for it (its console still says it)
//   ban {id, days, note}          suspended that many days (0: for good); unban {id}
//   warn {id, text}               a private message from LAIKA's account (Social's inbox, at once)
//   rooms / closeroom {code} / roomsay {code, text}
//   chat / chatdel {id} / chatsay {text}
//   news / newssave {ids, date, items: [{lang, title, text}]} / newsdel {ids}
//   notice {es, pt, en}           three lines of LAIKA's in the general chat
//   log {q}                       the rooms' comings and goings (room_log)

import PAGE_HTML from "./admin.html";
import LOGO from "./admin_logo.webp";
import ICON from "./admin_icon.png";

const LAIKA_AVATAR = 63;           // the team's
const LAIKA_ID = 1;                // LAIKA_OFICIAL: the account the warnings come from
const BAN_FOREVER = 2147483647;
const RENAME_HOLD_S = 10 * 365 * 86400;   // a name the admin took away stays its old owner's (its console logs in with it)
const NEWS_LANGS = ["es", "en", "pt", "fr", "de", "it", "ru"];
const NEWS_LEN = 300;
const USERS_PAGE = 50;

const json = (data, status = 200) =>
  new Response(JSON.stringify(data), { status, headers: { "content-type": "application/json; charset=utf-8", "cache-control": "no-store" } });

export async function adminRoute(request, url, env, h) {
  if (url.pathname === "/admin" || url.pathname === "/admin/")
    return new Response(PAGE_HTML, { headers: { "content-type": "text/html; charset=utf-8", "cache-control": "no-store",
      "x-frame-options": "DENY", "referrer-policy": "no-referrer" } });
  // The page's pictures: the LAIKA 64 logo and its icon.
  if (url.pathname === "/admin/logo.webp" || url.pathname === "/admin/icon.png")
    return new Response(url.pathname.endsWith(".webp") ? LOGO : ICON, { headers: { "content-type": url.pathname.endsWith(".webp") ? "image/webp" : "image/png",
      "cache-control": "public, max-age=86400" } });
  const m = /^\/admin\/api\/([a-z]+)$/.exec(url.pathname);
  if (!m || request.method !== "POST") return json({ error: "not found" }, 404);
  if (!env.ADMIN_KEY) return json({ error: "ADMIN_KEY sin configurar" }, 503);
  // Compared as hashes: the time taken says nothing of the key.
  if ((await h.sha256(request.headers.get("x-admin-key") ?? "")) !== (await h.sha256(env.ADMIN_KEY))) return json({ error: "clave" }, 401);
  let body = {};
  try {
    body = await request.json();
  } catch (e) {}
  try {
    return json(await command(m[1], body ?? {}, env, h));
  } catch (e) {
    console.log("admin " + m[1] + ": " + e);
    return json({ error: String(e.message ?? e) }, 500);
  }
}

async function command(cmd, b, env, h) {
  const db = env.DB, t = h.now();
  const id = parseInt(b.id, 10) || 0;
  switch (cmd) {
    case "summary": {
      const today = h.dayOf(t), week = h.weekOf(t);
      const [online, rooms, made, total, days, games] = await db.batch([
        db.prepare("SELECT COUNT(*) AS n FROM users WHERE seen > ?").bind(t - h.ONLINE_S),
        db.prepare("SELECT SUM(started = 0) AS waiting, SUM(started > 0) AS playing FROM rooms WHERE updated > CASE WHEN started > 0 THEN ? ELSE ? END")
          .bind(t - h.ROOM_LIST_PLAY_S, t - h.ROOM_LIST_S),
        db.prepare("SELECT COUNT(*) AS n FROM daily d JOIN users u ON u.id = d.user WHERE d.day = ? AND (u.created - 25200) / 86400 = ?").bind(today, today),
        db.prepare("SELECT COUNT(*) AS n FROM users"),
        db.prepare("SELECT day, COUNT(*) AS n FROM daily WHERE day > ? GROUP BY day ORDER BY day").bind(today - 30),
        db.prepare("SELECT game, SUM(minutes) AS minutes, COUNT(DISTINCT user) AS players FROM online_week WHERE week = ? GROUP BY code ORDER BY minutes DESC LIMIT 10").bind(week),
      ]);
      const perDay = days.results.map((d) => ({ day: d.day, date: new Date((d.day * 86400 + 25200) * 1000).toISOString().slice(0, 10), n: d.n }));
      const last7 = await db.prepare("SELECT COUNT(DISTINCT user) AS n FROM daily WHERE day > ?").bind(today - 7).first();
      return {
        online: online.results[0].n, waiting: rooms.results[0].waiting ?? 0, playing: rooms.results[0].playing ?? 0,
        newToday: made.results[0].n, total: total.results[0].n, activeToday: perDay.find((d) => d.day === today)?.n ?? 0,
        activeWeek: last7.n, perDay, games: games.results,
      };
    }
    case "users": {
      const q = String(b.q ?? "").toLowerCase().replace(/[^a-z0-9_]/g, "");
      const offset = Math.max(0, parseInt(b.offset, 10) || 0);
      const where = [], args = [];
      if (q) where.push("lower LIKE ?"), args.push("%" + q + "%");
      if (b.filter === "online") where.push("seen > ?"), args.push(t - h.ONLINE_S);
      if (b.filter === "banned") where.push("banned > ?"), args.push(t);
      if (b.filter === "new") where.push("created > ?"), args.push(t - 7 * 86400);
      const order = b.filter === "new" ? "created DESC" : "(seen > " + (t - h.ONLINE_S) + ") DESC, seen DESC";
      const { results } = await db.prepare("SELECT id, name, country, avatar, created, seen, status, minutes, ms, conn, banned, ban_note FROM users " +
        (where.length ? "WHERE " + where.join(" AND ") : "") + " ORDER BY " + order + " LIMIT ? OFFSET ?").bind(...args, USERS_PAGE + 1, offset).all();
      return { now: t, online: h.ONLINE_S, more: results.length > USERS_PAGE, users: results.slice(0, USERS_PAGE) };
    }
    case "user": {
      const u = await db.prepare("SELECT id, name, lower, country, avatar, created, seen, status, minutes, ms, conn, banned, ban_note FROM users WHERE id = ?")
        .bind(id).first();
      if (!u) throw new Error("no existe");
      const [games, friends, chat, rooms, held] = await db.batch([
        db.prepare("SELECT game, minutes FROM played WHERE user = ? ORDER BY minutes DESC LIMIT 20").bind(id),
        db.prepare("SELECT u.id, u.name, f.at FROM friends f JOIN users u ON u.id = f.friend WHERE f.user = ? ORDER BY u.lower").bind(id),
        db.prepare("SELECT id, at, text FROM chat WHERE tag = ? ORDER BY id DESC LIMIT 30").bind(u.name),
        db.prepare("SELECT at, code, what FROM room_log WHERE tag = ? COLLATE NOCASE ORDER BY at DESC LIMIT 30").bind(u.name),
        db.prepare("SELECT lower, until FROM held_names WHERE owner = ?").bind(id),
      ]);
      return { now: t, online: h.ONLINE_S, user: u, games: games.results, friends: friends.results, chat: chat.results, rooms: rooms.results, held: held.results };
    }
    case "rename": {
      const tag = String(b.tag ?? "");
      if (!h.TAG_RE.test(tag)) throw new Error("3 a 15 letras, números o _");
      const lower = tag.toLowerCase();
      const old = await db.prepare("SELECT lower FROM users WHERE id = ?").bind(id).first();
      if (!old) throw new Error("no existe");
      const taken = await db.prepare("SELECT id FROM users WHERE lower = ?").bind(lower).first();
      if (taken && taken.id !== id) throw new Error("ese gamertag ya existe");
      const held = await db.prepare("SELECT owner FROM held_names WHERE lower = ? AND until >= ?").bind(lower, t).first();
      if (held && held.owner !== id) throw new Error("ese gamertag está reservado para otro jugador");
      const steps = [db.prepare("UPDATE users SET name = ?, lower = ? WHERE id = ?").bind(tag, lower, id),
        db.prepare("DELETE FROM held_names WHERE lower = ?").bind(lower)];
      if (old.lower !== lower)
        steps.push(db.prepare("INSERT OR REPLACE INTO held_names (lower, owner, until) VALUES (?, ?, ?)").bind(old.lower, id, t + RENAME_HOLD_S));
      await db.batch(steps);
      await h.lobbyBump(env);
      return { ok: true };
    }
    case "ban": {
      const days = Math.max(0, parseInt(b.days, 10) || 0);
      const until = days ? t + days * 86400 : BAN_FOREVER;
      const r = await db.prepare("UPDATE users SET banned = ?, ban_note = ?, seen = MIN(seen, ?) WHERE id = ?")
        .bind(until, h.clean(b.note, 200), t - h.ONLINE_S, id).run();
      if (!r.meta.changes) throw new Error("no existe");
      await h.lobbyBump(env);   // out of the players online at once
      return { ok: true, until };
    }
    case "warn": {
      const text = h.clean(b.text, h.DM_LEN);
      if (!text) throw new Error("texto vacío");
      if (id === LAIKA_ID || !(await db.prepare("SELECT 1 FROM users WHERE id = ?").bind(id).first())) throw new Error("no existe");
      await db.prepare("INSERT INTO dm (from_id, to_id, at, text) VALUES (?, ?, ?, ?)").bind(LAIKA_ID, id, t, text).run();
      // Told at once to its consoles listening (as /v1/dm does); the others get it with their next ping.
      try {
        const from = await db.prepare("SELECT name FROM users WHERE id = ?").bind(LAIKA_ID).first();
        await env.INBOX.get(env.INBOX.idFromName("u" + id))
          .fetch("https://inbox/push?" + new URLSearchParams({ from: String(LAIKA_ID), line: "dm	" + from.name, kind: "dm" }));
      } catch (e) {}
      return { ok: true };
    }
    case "unban":
      await db.prepare("UPDATE users SET banned = 0, ban_note = '' WHERE id = ?").bind(id).run();
      return { ok: true };
    case "rooms": {
      const { results } = await db.prepare("SELECT code, host, avatar, players, size, game, name, locked, lan, started, tags, updated FROM rooms " +
        "WHERE updated > CASE WHEN started > 0 THEN ? ELSE ? END ORDER BY started > 0 DESC, updated DESC").bind(t - h.ROOM_LIST_PLAY_S, t - h.ROOM_LIST_S).all();
      return { now: t, rooms: results };
    }
    case "closeroom":
    case "roomsay": {
      const code = String(b.code ?? "");
      if (!/^[0-9]{6}$/.test(code)) throw new Error("código");
      const args = new URLSearchParams({ op: cmd === "closeroom" ? "close" : "say", text: String(b.text ?? "") });
      const r = await env.ROOMS.get(env.ROOMS.idFromName(code)).fetch("https://room/admin?" + args);
      if (r.status === 404) {
        await db.prepare("DELETE FROM rooms WHERE code = ?").bind(code).run();   // a row left of a room already gone
        await h.lobbyBump(env);
        throw new Error("la sala ya no existe");
      }
      if (!r.ok) throw new Error(await r.text());
      return { ok: true };
    }
    case "chat": {
      const { results } = await db.prepare("SELECT c.id, c.at, c.tag, c.avatar, c.text, u.id AS user FROM chat c LEFT JOIN users u ON u.lower = lower(c.tag) " +
        "ORDER BY c.id DESC LIMIT 150").all();
      return { now: t, chat: results };
    }
    case "chatdel":
      await db.prepare("DELETE FROM chat WHERE id = ?").bind(id).run();
      await h.lobbyBump(env);
      return { ok: true };
    case "chatsay":
    case "notice": {
      const lines = (cmd === "notice" ? [b.es, b.pt, b.en] : [b.text]).map((x) => h.clean(x, h.CHAT_LEN)).filter((x) => x);
      if (!lines.length) throw new Error("texto vacío");
      await db.batch([
        ...lines.map((text, i) => db.prepare("INSERT INTO chat (at, tag, avatar, text) VALUES (?, 'LAIKA', ?, ?)").bind(t + i, LAIKA_AVATAR, text)),
        db.prepare("DELETE FROM chat WHERE id <= (SELECT MAX(id) FROM chat) - ?").bind(h.CHAT_KEEP),
      ]);
      await h.lobbyBump(env);
      return { ok: true };
    }
    case "news": {
      // Each item: the rows of one date at the same place in each language (the k-th of that date by id).
      const { results } = await db.prepare("SELECT id, date, lang, title, text FROM news ORDER BY date DESC, id").all();
      const items = new Map(), seen = new Map();
      for (const r of results) {
        const k = r.date + "|" + r.lang, n = seen.get(k) ?? 0;
        seen.set(k, n + 1);
        const key = r.date + "#" + n;
        if (!items.has(key)) items.set(key, { date: r.date, ids: [], langs: {} });
        const it = items.get(key);
        it.ids.push(r.id);
        it.langs[r.lang] = { title: r.title, text: r.text };
      }
      return { langs: NEWS_LANGS, max: NEWS_LEN, news: [...items.values()] };
    }
    case "newssave": {
      const date = String(b.date ?? "");
      if (!/^\d{4}-\d{2}-\d{2}$/.test(date)) throw new Error("fecha");
      const items = (Array.isArray(b.items) ? b.items : []).filter((x) => NEWS_LANGS.includes(x.lang))
        .map((x) => ({ lang: x.lang, title: h.clean(x.title, NEWS_LEN), text: h.clean(x.text, NEWS_LEN) })).filter((x) => x.title && x.text);
      if (!items.some((x) => x.lang === "en")) throw new Error("falta el inglés (los idiomas sin texto usan el inglés)");
      const ids = (Array.isArray(b.ids) ? b.ids : []).map((x) => parseInt(x, 10)).filter((x) => x > 0);
      await db.batch([
        ...ids.map((x) => db.prepare("DELETE FROM news WHERE id = ?").bind(x)),
        ...items.map((x) => db.prepare("INSERT INTO news (date, lang, title, text) VALUES (?, ?, ?, ?)").bind(date, x.lang, x.title, x.text)),
      ]);
      return { ok: true };
    }
    case "newsdel": {
      const ids = (Array.isArray(b.ids) ? b.ids : []).map((x) => parseInt(x, 10)).filter((x) => x > 0);
      if (ids.length) await db.batch(ids.map((x) => db.prepare("DELETE FROM news WHERE id = ?").bind(x)));
      return { ok: true };
    }
    case "log": {
      const q = String(b.q ?? "").trim();
      const { results } = await (q
        ? db.prepare("SELECT at, code, tag, what, players, started FROM room_log WHERE code = ? OR tag = ? COLLATE NOCASE ORDER BY at DESC LIMIT 300").bind(q, q)
        : db.prepare("SELECT at, code, tag, what, players, started FROM room_log ORDER BY at DESC LIMIT 300")).all();
      return { now: t, log: results };
    }
  }
  throw new Error("orden desconocida");
}
