import type { Db, Target } from "./db.ts";

const CACHE_LIMIT = 100_000;

type Done = (err: Error | null) => void;

/** Location header values must be visible ASCII; percent-encode everything else. */
export function toLocation(url: string): string {
  return url.toWellFormed().replace(/[^\x21-\x7e]+/g, encodeURIComponent);
}

/**
 * The redirect hot path: an in-memory slug cache plus group-committed click counting.
 *
 * Clicks that arrive in the same event-loop turn are summed and written in one
 * transaction, and each caller is told only after that transaction has committed.
 */
export class Redirects {
  #db: Db;
  #cache = new Map<string, Target>();
  #clicks = new Map<number, number>();
  #waiting: Done[] = [];

  constructor(db: Db) {
    this.#db = db;
  }

  lookup(slug: string): Target | undefined {
    let target = this.#cache.get(slug);
    if (target) return target;
    const row = this.#db.target.get(slug);
    if (!row) return undefined; // misses are not cached, so a new link works at once
    target = { id: row.id, location: toLocation(row.url) };
    if (this.#cache.size >= CACHE_LIMIT) {
      this.#cache.delete(this.#cache.keys().next().value!);
    }
    this.#cache.set(slug, target);
    return target;
  }

  forget(slug: string): void {
    this.#cache.delete(slug);
  }

  count(id: number, done: Done): void {
    if (this.#waiting.length === 0) setImmediate(() => this.flush());
    this.#clicks.set(id, (this.#clicks.get(id) ?? 0) + 1);
    this.#waiting.push(done);
  }

  flush(): void {
    if (this.#waiting.length === 0) return;
    const clicks = this.#clicks;
    const waiting = this.#waiting;
    this.#clicks = new Map();
    this.#waiting = [];
    let failure: Error | null = null;
    try {
      this.#db.addClickBatch(clicks);
    } catch (err) {
      failure = err as Error; // the transaction rolled back: nobody gets a 302
    }
    for (const done of waiting) done(failure);
  }
}
