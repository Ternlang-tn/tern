import assert from "node:assert/strict";
import { spawn, type ChildProcess } from "node:child_process";
import { once } from "node:events";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createInterface } from "node:readline";
import { it } from "node:test";

const server = new URL("../src/server.ts", import.meta.url).pathname;

async function launch(dbPath: string): Promise<{ child: ChildProcess; base: string }> {
  const child = spawn(process.execPath, [server], {
    env: { ...process.env, PORT: "0", DB_PATH: dbPath, APP_SECRET: "s" },
    stdio: ["ignore", "pipe", "inherit"],
  });
  for await (const line of createInterface({ input: child.stdout! })) {
    const port = /listening on .*:(\d+)$/.exec(line)?.[1];
    if (port) return { child, base: `http://127.0.0.1:${port}` };
  }
  throw new Error("server did not start");
}

it("keeps every answered click when the process is killed", async () => {
  const dir = mkdtempSync(join(tmpdir(), "links-crash-"));
  const dbPath = join(dir, "nested", "app.db");
  let { child, base } = await launch(dbPath);
  try {
    const post = (path: string, body: unknown, token?: string) =>
      fetch(base + path, {
        method: "POST",
        headers: token ? { authorization: `Bearer ${token}` } : {},
        body: JSON.stringify(body),
      }).then((r) => r.json() as Promise<any>);

    const credentials = { email: "c@example.com", password: "long enough" };
    await post("/api/signup", credentials);
    const { token } = await post("/api/login", credentials);
    await post("/api/links", { url: "https://example.com/", slug: "crash" }, token);
    const hits = await Promise.all(Array.from({ length: 200 }, () => fetch(`${base}/crash`, { redirect: "manual" })));
    assert.ok(hits.every((r) => r.status === 302));

    child.kill("SIGKILL");
    await once(child, "exit");
    ({ child, base } = await launch(dbPath));

    const link = await fetch(`${base}/api/links/crash`, { headers: { authorization: `Bearer ${token}` } });
    assert.equal(((await link.json()) as { clicks: number }).clicks, 200);

    child.kill("SIGTERM");
    const [code] = await once(child, "exit");
    assert.equal(code, 0);
  } finally {
    if (child.exitCode === null) child.kill("SIGKILL");
    rmSync(dir, { recursive: true, force: true });
  }
});
