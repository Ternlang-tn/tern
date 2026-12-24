import { createHmac, randomBytes, scrypt, timingSafeEqual, type ScryptOptions } from "node:crypto";

// One of the OWASP-recommended scrypt settings (32 MiB per hash).
const PARAMS = { N: 2 ** 15, r: 8, p: 3 };
const KEY_LENGTH = 32;
const TOKEN_TTL_SECONDS = 30 * 24 * 60 * 60;

function derive(password: string, salt: Buffer, { N, r, p }: typeof PARAMS): Promise<Buffer> {
  const options: ScryptOptions = { N, r, p, maxmem: 256 * N * r };
  return new Promise((resolve, reject) => {
    scrypt(password, salt, KEY_LENGTH, options, (err, key) => (err ? reject(err) : resolve(key)));
  });
}

export async function hashPassword(password: string): Promise<string> {
  const salt = randomBytes(16);
  const key = await derive(password, salt, PARAMS);
  return ["scrypt", PARAMS.N, PARAMS.r, PARAMS.p, salt.toString("base64url"), key.toString("base64url")].join("$");
}

export async function verifyPassword(password: string, stored: string): Promise<boolean> {
  const [, N, r, p, salt, key] = stored.split("$");
  const actual = await derive(password, Buffer.from(salt!, "base64url"), { N: Number(N), r: Number(r), p: Number(p) });
  return timingSafeEqual(actual, Buffer.from(key!, "base64url"));
}

function sign(payload: string, secret: string): Buffer {
  return createHmac("sha256", secret).update(payload).digest();
}

export function issueToken(userId: number, secret: string, now = Date.now()): string {
  const payload = `${userId}.${Math.floor(now / 1000) + TOKEN_TTL_SECONDS}`;
  return `${payload}.${sign(payload, secret).toString("base64url")}`;
}

/** The user id the token was issued to, or null if it is forged, malformed or expired. */
export function verifyToken(token: string, secret: string, now = Date.now()): number | null {
  const match = /^((\d{1,15})\.(\d{1,15}))\.([A-Za-z0-9_-]{43})$/.exec(token);
  if (!match) return null;
  const [, payload, userId, expires, signature] = match;
  const expected = sign(payload!, secret).toString("base64url");
  if (!timingSafeEqual(Buffer.from(signature!), Buffer.from(expected))) return null;
  return Number(expires) * 1000 > now ? Number(userId) : null;
}
