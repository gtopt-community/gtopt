/**
 * Per-job access keys for the gtopt webservice.
 *
 * With one shared API token every client could list, read and stop every
 * job.  In job-key mode each job gets its own random key when it is
 * created:
 *
 *  - `POST /api/jobs` returns it once as `jobKey`; only its SHA-256 is
 *    stored (`keyHash` in job.json, never returned by the API);
 *  - every `/api/jobs/<token>/...` request must present it in the
 *    `X-GTOpt-Job-Key` header (otherwise: 404, as for an unknown job);
 *  - `GET /api/jobs` lists only the jobs whose key the client presents
 *    (comma-separated keys in the same header).
 *
 * `GTOPT_WEBSERVICE_JOB_KEYS` = `auto` (default) | `on` | `off`.  `auto`
 * turns the keys on when the service binds a non-loopback address
 * (`GTOPT_WEBSERVICE_HOST`), i.e. when several users can reach it; the
 * loopback single-user setup keeps working without keys.
 *
 * Pure helpers (no Next.js imports) so jest can cover them directly.
 */

import { createHash, randomBytes } from "crypto";
import { constantTimeEqual, isLoopbackHostname } from "./security";

export const JOB_KEYS_ENV = "GTOPT_WEBSERVICE_JOB_KEYS";
export const JOB_KEY_HEADER = "x-gtopt-job-key";

/** Most keys one request may present (header size bound). */
export const MAX_PRESENTED_KEYS = 500;

/** Whether job keys are enforced. */
export function jobKeysEnabled(
  env: Record<string, string | undefined> = process.env
): boolean {
  const mode = (env[JOB_KEYS_ENV] ?? "auto").trim().toLowerCase() || "auto";
  if (mode === "on") return true;
  if (mode === "off") return false;
  if (mode !== "auto") {
    throw new Error(`${JOB_KEYS_ENV}=${mode} is invalid; use auto, on or off`);
  }
  const host = (env.GTOPT_WEBSERVICE_HOST ?? "").trim();
  return host !== "" && !isLoopbackHostname(host);
}

/** SHA-256 (hex) of a job key: what job.json stores. */
export function hashJobKey(key: string): string {
  return createHash("sha256").update(`gtopt-job-key:${key}`).digest("hex");
}

/** A fresh random job key and its hash. */
export function newJobKey(): { key: string; hash: string } {
  const key = randomBytes(32).toString("base64url");
  return { key, hash: hashJobKey(key) };
}

/** Keys presented in the `X-GTOpt-Job-Key` header (comma separated). */
export function presentedJobKeys(header: string | null | undefined): string[] {
  if (!header) return [];
  return header
    .split(",")
    .map((s) => s.trim())
    .filter((s) => s.length > 0 && s.length <= 128)
    .slice(0, MAX_PRESENTED_KEYS);
}

/** True when one of `keys` hashes to `keyHash` (constant-time compare). */
export function jobKeyMatches(keyHash: string | undefined, keys: readonly string[]): boolean {
  if (!keyHash) return false;
  let ok = false;
  for (const key of keys) {
    // No early exit: the work does not depend on which key matched.
    if (constantTimeEqual(hashJobKey(key), keyHash)) ok = true;
  }
  return ok;
}

/**
 * May the request (presenting `header`) access a job stored with
 * `keyHash`?  Always true when job keys are off.
 */
export function jobAccessAllowed(
  keyHash: string | undefined,
  header: string | null | undefined,
  env: Record<string, string | undefined> = process.env
): boolean {
  if (!jobKeysEnabled(env)) return true;
  return jobKeyMatches(keyHash, presentedJobKeys(header));
}

/** A job record as returned by the API (without its key hash). */
export function publicJob<T extends { keyHash?: string }>(job: T): Omit<T, "keyHash"> {
  const { keyHash: _omit, ...rest } = job;
  return rest;
}
