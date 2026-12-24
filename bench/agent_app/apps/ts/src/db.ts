import { mkdirSync } from "node:fs";
import { dirname } from "node:path";
import Database from "better-sqlite3";

export interface Link {
  slug: string;
  url: string;
  clicks: number;
}

export interface Target {
  id: number;
  location: string;
}

const SCHEMA = `
CREATE TABLE IF NOT EXISTS users (
  id       INTEGER PRIMARY KEY AUTOINCREMENT,
  email    TEXT NOT NULL UNIQUE,
  password TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS links (
  -- AUTOINCREMENT: ids are never reused, so a pending click can never land on a newer link.
  id      INTEGER PRIMARY KEY AUTOINCREMENT,
  user_id INTEGER NOT NULL REFERENCES users(id),
  slug    TEXT NOT NULL UNIQUE,
  url     TEXT NOT NULL,
  clicks  INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS links_by_user ON links(user_id, id);
`;

export function openDatabase(path: string) {
  if (path !== ":memory:") mkdirSync(dirname(path), { recursive: true });
  const db = new Database(path);
  db.pragma("journal_mode = WAL");
  // NORMAL: a commit survives a process crash; only power loss or an OS crash can undo recent ones.
  db.pragma("synchronous = NORMAL");
  db.pragma("foreign_keys = ON");
  db.pragma("busy_timeout = 2000");
  db.exec(SCHEMA);

  const addClicks = db.prepare<[number, number]>("UPDATE links SET clicks = clicks + ? WHERE id = ?");

  return {
    insertUser: db.prepare<[string, string]>("INSERT INTO users (email, password) VALUES (?, ?)"),
    userByEmail: db.prepare<[string], { id: number; password: string }>(
      "SELECT id, password FROM users WHERE email = ?",
    ),
    userExists: db.prepare<[number], { id: number }>("SELECT id FROM users WHERE id = ?"),
    insertLink: db.prepare<[number, string, string]>("INSERT INTO links (user_id, slug, url) VALUES (?, ?, ?)"),
    linksByUser: db.prepare<[number], Link>(
      "SELECT slug, url, clicks FROM links WHERE user_id = ? ORDER BY id DESC",
    ),
    linkOfUser: db.prepare<[string, number], Link>(
      "SELECT slug, url, clicks FROM links WHERE slug = ? AND user_id = ?",
    ),
    deleteLink: db.prepare<[string, number]>("DELETE FROM links WHERE slug = ? AND user_id = ?"),
    target: db.prepare<[string], { id: number; url: string }>("SELECT id, url FROM links WHERE slug = ?"),
    addClickBatch: db.transaction((batch: Map<number, number>) => {
      for (const [id, n] of batch) addClicks.run(n, id);
    }),
    close: () => db.close(),
  };
}

export type Db = ReturnType<typeof openDatabase>;

export function isUniqueViolation(err: unknown): boolean {
  return (err as { code?: unknown } | null)?.code === "SQLITE_CONSTRAINT_UNIQUE";
}
