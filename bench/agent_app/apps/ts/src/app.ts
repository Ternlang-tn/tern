import { randomInt } from "node:crypto";
import Fastify, { type FastifyReply, type FastifyRequest } from "fastify";
import { hashPassword, issueToken, verifyPassword, verifyToken } from "./auth.ts";
import { isUniqueViolation, openDatabase } from "./db.ts";
import { Redirects } from "./redirects.ts";
import { collect, emailError, fields, passwordError, slugError, urlError } from "./validate.ts";

const SLUG_ALPHABET = "abcdefghijklmnopqrstuvwxyz0123456789";
/** Slugs that a fixed route would shadow. */
const RESERVED_SLUGS = new Set(["healthz"]);

function randomSlug(): string {
  let slug = "";
  for (let i = 0; i < 7; i++) slug += SLUG_ALPHABET[randomInt(SLUG_ALPHABET.length)];
  return slug;
}

declare module "fastify" {
  interface FastifyRequest {
    userId: number;
  }
}

type SlugRoute = { Params: { slug: string } };

export interface Options {
  dbPath: string;
  secret: string;
}

export async function buildApp({ dbPath, secret }: Options) {
  const db = openDatabase(dbPath);
  const redirects = new Redirects(db);
  // Compared against when the email is unknown, so both login failures take as long.
  const decoyHash = await hashPassword("decoy password");

  const fail = (reply: FastifyReply, status: number, message: string) =>
    reply.code(status).send({ error: message });
  const notFound = (reply: FastifyReply) => fail(reply, 404, "not found");

  const app = Fastify({
    bodyLimit: 64 * 1024,
    forceCloseConnections: "idle",
    // Errors raised by the router itself, such as a bad %-escape or an over-long slug.
    frameworkErrors: (err, _request, reply) => {
      if (err.code === "FST_ERR_BAD_URL") fail(reply as FastifyReply, 400, "bad url");
      else notFound(reply as FastifyReply);
    },
  });

  // Every body is JSON, whatever Content-Type the client claims.
  const parseJson = app.getDefaultJsonParser("ignore", "ignore");
  app.removeAllContentTypeParsers();
  app.addContentTypeParser("*", { parseAs: "string" }, (request, body, done) => {
    if (body === "") done(null, undefined);
    else parseJson(request, body as string, done);
  });

  app.setNotFoundHandler((_request, reply) => notFound(reply));
  app.setErrorHandler<Error & { statusCode?: number }>((err, _request, reply) => {
    const status = err.statusCode ?? 500;
    if (status >= 500) console.error(err);
    return fail(reply, status, status >= 500 ? "internal error" : err.message);
  });
  app.addHook("onClose", async () => {
    redirects.flush();
    db.close();
  });

  app.get("/healthz", (_request, reply) => reply.type("text/plain; charset=utf-8").send("ok"));

  app.post("/api/signup", async (request, reply) => {
    if (request.body === undefined) return fail(reply, 400, "a JSON body is required");
    const { email, password } = fields(request.body);
    const errors = collect({ email: emailError(email), password: passwordError(password) });
    if (errors) return reply.code(422).send({ errors });

    const key = (email as string).toLowerCase();
    if (db.userByEmail.get(key)) return fail(reply, 409, "email already taken");
    const hash = await hashPassword(password as string);
    try {
      const { lastInsertRowid } = db.insertUser.run(key, hash);
      return reply.code(201).send({ id: Number(lastInsertRowid) });
    } catch (err) {
      if (isUniqueViolation(err)) return fail(reply, 409, "email already taken");
      throw err;
    }
  });

  app.post("/api/login", async (request, reply) => {
    if (request.body === undefined) return fail(reply, 400, "a JSON body is required");
    const { email, password } = fields(request.body);
    if (typeof email === "string" && typeof password === "string") {
      const user = db.userByEmail.get(email.toLowerCase());
      const matches = await verifyPassword(password, user?.password ?? decoyHash);
      if (user && matches) return reply.send({ token: issueToken(user.id, secret) });
    }
    return fail(reply, 401, "wrong email or password");
  });

  await app.register(
    async (links) => {
      links.decorateRequest("userId", 0);
      // onRequest runs before the body is read, so a stranger always gets 401.
      links.addHook("onRequest", async (request: FastifyRequest, reply) => {
        const token = /^Bearer +(\S+)$/i.exec(request.headers.authorization ?? "")?.[1];
        const userId = token ? verifyToken(token, secret) : null;
        if (userId === null || !db.userExists.get(userId)) return fail(reply, 401, "unauthorized");
        request.userId = userId;
      });

      links.post("", async (request, reply) => {
        if (request.body === undefined) return fail(reply, 400, "a JSON body is required");
        const body = fields(request.body);
        const chosen = body.slug ?? undefined;
        const errors = collect({
          url: urlError(body.url),
          slug: chosen === undefined ? undefined : slugError(chosen),
        });
        if (errors) return reply.code(422).send({ errors });

        const url = body.url as string;
        for (let attempt = 0; attempt < 5; attempt++) {
          const slug = (chosen as string | undefined) ?? randomSlug();
          if (!RESERVED_SLUGS.has(slug)) {
            try {
              db.insertLink.run(request.userId, slug, url);
              return reply.code(201).send({ slug, url, clicks: 0 });
            } catch (err) {
              if (!isUniqueViolation(err)) throw err;
            }
          }
          if (chosen !== undefined) return fail(reply, 409, "slug already taken");
        }
        throw new Error("could not find a free random slug");
      });

      links.get("", (request, reply) => reply.send(db.linksByUser.all(request.userId)));

      links.get<SlugRoute>("/:slug", (request, reply) => {
        const link = db.linkOfUser.get(request.params.slug, request.userId);
        return link ? reply.send(link) : notFound(reply);
      });

      links.delete<SlugRoute>("/:slug", (request, reply) => {
        const { slug } = request.params;
        if (db.deleteLink.run(slug, request.userId).changes === 0) return notFound(reply);
        redirects.forget(slug);
        return reply.code(204).send();
      });
    },
    { prefix: "/api/links" },
  );

  // HEAD says where a link goes without counting a click.
  app.head<SlugRoute>("/:slug", (request, reply) => {
    const target = redirects.lookup(request.params.slug);
    return target ? reply.code(302).header("location", target.location).send() : notFound(reply);
  });

  app.get<SlugRoute>("/:slug", { exposeHeadRoute: false }, (request, reply) => {
    const target = redirects.lookup(request.params.slug);
    if (!target) {
      notFound(reply);
      return;
    }
    // Answered once the click is committed.
    redirects.count(target.id, (err) => {
      if (err) reply.send(err);
      else reply.code(302).header("location", target.location).send();
    });
  });

  return app;
}
