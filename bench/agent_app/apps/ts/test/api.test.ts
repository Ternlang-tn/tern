import assert from "node:assert/strict";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { after, before, describe, it } from "node:test";
import Database from "better-sqlite3";
import { buildApp } from "../src/app.ts";
import { issueToken, verifyToken } from "../src/auth.ts";

const dir = mkdtempSync(join(tmpdir(), "links-test-"));
const dbPath = join(dir, "app.db");
const secret = "test-secret";

let app: Awaited<ReturnType<typeof buildApp>>;
let base: string;

async function start() {
  app = await buildApp({ dbPath, secret });
  base = await app.listen({ port: 0, host: "127.0.0.1" });
}

async function call(method: string, path: string, { token, body, raw }: { token?: string; body?: unknown; raw?: string } = {}) {
  const headers: Record<string, string> = {};
  if (token) headers.authorization = `Bearer ${token}`;
  const payload = raw ?? (body === undefined ? undefined : JSON.stringify(body));
  if (payload !== undefined) headers["content-type"] = "application/json";
  const res = await fetch(base + path, { method, headers, body: payload, redirect: "manual" });
  const text = await res.text();
  const json = res.headers.get("content-type")?.includes("json") && text ? JSON.parse(text) : undefined;
  return { status: res.status, headers: res.headers, text, json };
}

async function account(email: string) {
  const password = "correct horse";
  assert.equal((await call("POST", "/api/signup", { body: { email, password } })).status, 201);
  const login = await call("POST", "/api/login", { body: { email, password } });
  assert.equal(login.status, 200);
  return login.json.token as string;
}

describe("link shortener", () => {
  let alice: string;
  let bob: string;

  before(async () => {
    await start();
    alice = await account("alice@example.com");
    bob = await account("bob@example.com");
  });

  after(async () => {
    await app.close();
    rmSync(dir, { recursive: true, force: true });
  });

  it("answers the health check", async () => {
    const res = await call("GET", "/healthz");
    assert.deepEqual([res.status, res.text], [200, "ok"]);
  });

  it("validates signup, listing every failing field", async () => {
    const res = await call("POST", "/api/signup", { body: { email: "nope", password: "short" } });
    assert.equal(res.status, 422);
    assert.deepEqual(Object.keys(res.json.errors).sort(), ["email", "password"]);
    for (const email of ["a@localhost", "a.b@c", 5]) {
      const bad = await call("POST", "/api/signup", { body: { email, password: "long enough" } });
      assert.deepEqual(Object.keys(bad.json.errors), ["email"]);
    }
  });

  it("treats emails case-insensitively, also under a race", async () => {
    const taken = await call("POST", "/api/signup", { body: { email: "ALICE@Example.com", password: "long enough" } });
    assert.equal(taken.status, 409);
    assert.equal(typeof taken.json.error, "string");
    const race = await Promise.all(
      ["race@example.com", "Race@example.com"].map((email) =>
        call("POST", "/api/signup", { body: { email, password: "long enough" } }),
      ),
    );
    assert.deepEqual(race.map((r) => r.status).sort(), [201, 409]);
    const login = await call("POST", "/api/login", { body: { email: "Alice@EXAMPLE.com", password: "correct horse" } });
    assert.equal(login.status, 200);
  });

  it("rejects bad logins", async () => {
    for (const body of [
      { email: "alice@example.com", password: "wrong horse" },
      { email: "who@example.com", password: "correct horse" },
      {},
    ]) {
      assert.equal((await call("POST", "/api/login", { body })).status, 401);
    }
  });

  it("stores only salted scrypt hashes", () => {
    const db = new Database(dbPath, { readonly: true });
    const rows = db.prepare("SELECT password FROM users").all() as { password: string }[];
    db.close();
    assert.ok(rows.every((r) => r.password.startsWith("scrypt$") && !r.password.includes("horse")));
    assert.equal(new Set(rows.map((r) => r.password)).size, rows.length);
  });

  it("answers 400 to malformed JSON", async () => {
    for (const path of ["/api/signup", "/api/login", "/api/links"]) {
      const res = await call("POST", path, { token: alice, raw: "{nope" });
      assert.equal(res.status, 400, path);
      assert.equal(typeof res.json.error, "string");
    }
  });

  it("requires a valid token", async () => {
    const forged = issueToken(1, "other-secret");
    const expired = issueToken(1, secret, 0);
    for (const token of [undefined, "junk", forged, expired]) {
      for (const [method, path] of [["GET", "/api/links"], ["POST", "/api/links"], ["GET", "/api/links/abc"], ["DELETE", "/api/links/abc"]] as const) {
        assert.equal((await call(method, path, { token })).status, 401);
      }
    }
    assert.equal(verifyToken(issueToken(7, secret), secret), 7);
  });

  it("creates, lists, reads and deletes links, privately", async () => {
    const first = await call("POST", "/api/links", { token: alice, body: { url: "https://example.com/1", slug: "first" } });
    assert.equal(first.status, 201);
    assert.deepEqual(first.json, { slug: "first", url: "https://example.com/1", clicks: 0 });
    const second = await call("POST", "/api/links", { token: alice, body: { url: "http://example.com/2" } });
    assert.match(second.json.slug, /^[a-z0-9]{7}$/);

    const list = await call("GET", "/api/links", { token: alice });
    assert.deepEqual(list.json.map((l: { slug: string }) => l.slug), [second.json.slug, "first"]);
    assert.deepEqual((await call("GET", "/api/links", { token: bob })).json, []);
    assert.equal((await call("GET", "/api/links/first", { token: bob })).status, 404);
    assert.equal((await call("DELETE", "/api/links/first", { token: bob })).status, 404);
    assert.equal((await call("GET", "/api/links/first", { token: alice })).status, 200);

    const taken = await call("POST", "/api/links", { token: bob, body: { url: "https://x.example", slug: "first" } });
    assert.equal(taken.status, 409);
    assert.equal((await call("DELETE", "/api/links/first", { token: alice })).status, 204);
    assert.equal((await call("DELETE", "/api/links/first", { token: alice })).status, 404);
    assert.equal((await call("GET", "/first")).status, 404);
  });

  it("validates links", async () => {
    const res = await call("POST", "/api/links", { token: alice, body: { url: "ftp://x", slug: "No" } });
    assert.equal(res.status, 422);
    assert.deepEqual(Object.keys(res.json.errors).sort(), ["slug", "url"]);
    for (const slug of ["ab", "a".repeat(33), "UPPER", "a_b", 7]) {
      const bad = await call("POST", "/api/links", { token: alice, body: { url: "https://x.example", slug } });
      assert.equal(bad.status, 422, String(slug));
    }
    const reserved = await call("POST", "/api/links", { token: alice, body: { url: "https://x.example", slug: "healthz" } });
    assert.equal(reserved.status, 409);
  });

  it("redirects, and does not carry a cached target or count over to a reused slug", async () => {
    const make = (url: string) => call("POST", "/api/links", { token: alice, body: { url, slug: "reuse" } });
    assert.equal((await call("GET", "/reuse")).status, 404);
    await make("https://one.example/");
    const hit = await call("GET", "/reuse");
    assert.deepEqual([hit.status, hit.headers.get("location")], [302, "https://one.example/"]);
    assert.equal((await call("HEAD", "/reuse")).status, 302);
    assert.equal((await call("GET", "/api/links/reuse", { token: alice })).json.clicks, 1);
    await call("DELETE", "/api/links/reuse", { token: alice });
    await make("https://two.example/ünï code\r\nx");
    const next = await call("GET", "/reuse");
    assert.equal(next.headers.get("location"), "https://two.example/%C3%BCn%C3%AF%20code%0D%0Ax");
    assert.equal((await call("GET", "/api/links/reuse", { token: alice })).json.clicks, 1);
  });

  it("answers unknown paths with a JSON 404", async () => {
    for (const path of ["/missing", "/a/b/c", "/" + "a".repeat(500)]) {
      const res = await call("GET", path);
      assert.equal(res.status, 404, path);
      assert.equal(typeof res.json.error, "string");
    }
  });

  it("counts concurrent clicks exactly and keeps them across a restart", async () => {
    for (const slug of ["hot-one", "hot-two"]) {
      await call("POST", "/api/links", { token: alice, body: { url: "https://example.com/", slug } });
    }
    // 60 at a time: more simultaneous connects would overflow the OS accept queue.
    for (let round = 0; round < 10; round++) {
      const hits = Array.from({ length: 60 }, (_, i) => call("GET", i % 3 ? "/hot-one" : "/hot-two"));
      assert.ok((await Promise.all(hits)).every((r) => r.status === 302));
    }
    const clicks = async (slug: string) => (await call("GET", `/api/links/${slug}`, { token: alice })).json.clicks;
    assert.deepEqual([await clicks("hot-one"), await clicks("hot-two")], [400, 200]);

    await app.close();
    await start();
    assert.deepEqual([await clicks("hot-one"), await clicks("hot-two")], [400, 200]);
  });
});
