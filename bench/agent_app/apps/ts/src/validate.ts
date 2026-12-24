export type Errors = Record<string, string>;

const MAX_URL_LENGTH = 8192;
const SLUG = /^[a-z0-9-]{3,32}$/;

export function fields(body: unknown): Record<string, unknown> {
  return typeof body === "object" && body !== null && !Array.isArray(body) ? (body as Record<string, unknown>) : {};
}

export function emailError(email: unknown): string | undefined {
  if (typeof email !== "string") return "is required";
  const at = email.lastIndexOf("@");
  if (at < 0) return "must contain @";
  if (!email.slice(at + 1).includes(".")) return "domain must contain a .";
  if (email.length > 254) return "is too long";
  return undefined;
}

export function passwordError(password: unknown): string | undefined {
  if (typeof password !== "string") return "is required";
  if ([...password].length < 8) return "must be at least 8 characters";
  return undefined;
}

export function urlError(url: unknown): string | undefined {
  if (typeof url !== "string") return "is required";
  if (!url.startsWith("http://") && !url.startsWith("https://")) return "must start with http:// or https://";
  if (url.length > MAX_URL_LENGTH) return "is too long";
  if (!URL.canParse(url)) return "is not a valid URL";
  return undefined;
}

export function slugError(slug: unknown): string | undefined {
  if (typeof slug !== "string" || !SLUG.test(slug)) return "must be 3 to 32 characters of a-z, 0-9 or -";
  return undefined;
}

export function collect(checks: Record<string, string | undefined>): Errors | undefined {
  const failed = Object.entries(checks).filter((entry): entry is [string, string] => entry[1] !== undefined);
  return failed.length ? Object.fromEntries(failed) : undefined;
}
