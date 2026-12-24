import { buildApp } from "./app.ts";

const port = Number(process.env.PORT || 8080);
const dbPath = process.env.DB_PATH || "app.db";
const secret = process.env.APP_SECRET || "development-secret-change-me";

if (!process.env.APP_SECRET) console.warn("APP_SECRET is not set; using the development default");

const app = await buildApp({ dbPath, secret });
const address = await app.listen({ port, host: "::", backlog: 4096 }).catch(async (err: NodeJS.ErrnoException) => {
  if (err.code !== "EAFNOSUPPORT" && err.code !== "EADDRNOTAVAIL") throw err;
  return app.listen({ port, host: "0.0.0.0", backlog: 4096 }); // no IPv6 on this machine
});
console.log(`listening on ${address}`);

for (const signal of ["SIGINT", "SIGTERM"] as const) {
  process.once(signal, () => {
    // Connections that never finish a request must not keep the process alive.
    setTimeout(() => app.server.closeAllConnections(), 5_000).unref();
    app.close().then(
      () => process.exit(0),
      (err) => {
        console.error(err);
        process.exit(1);
      },
    );
  });
}
