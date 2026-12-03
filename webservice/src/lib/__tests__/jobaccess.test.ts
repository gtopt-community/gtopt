/**
 * Unit tests for src/lib/jobaccess.ts — per-job access keys.
 */

import {
  MAX_PRESENTED_KEYS,
  hashJobKey,
  jobAccessAllowed,
  jobKeyMatches,
  jobKeysEnabled,
  newJobKey,
  presentedJobKeys,
  publicJob,
} from "../jobaccess";

describe("jobKeysEnabled", () => {
  it("auto: off on loopback / unset, on for a non-loopback bind", () => {
    expect(jobKeysEnabled({})).toBe(false);
    expect(jobKeysEnabled({ GTOPT_WEBSERVICE_HOST: "127.0.0.1" })).toBe(false);
    expect(jobKeysEnabled({ GTOPT_WEBSERVICE_HOST: "localhost" })).toBe(false);
    expect(jobKeysEnabled({ GTOPT_WEBSERVICE_HOST: "0.0.0.0" })).toBe(true);
    expect(jobKeysEnabled({ GTOPT_WEBSERVICE_JOB_KEYS: "", GTOPT_WEBSERVICE_HOST: "10.0.0.2" })).toBe(true);
  });

  it("on / off override the bind address", () => {
    expect(jobKeysEnabled({ GTOPT_WEBSERVICE_JOB_KEYS: "on" })).toBe(true);
    expect(jobKeysEnabled({ GTOPT_WEBSERVICE_JOB_KEYS: "OFF", GTOPT_WEBSERVICE_HOST: "0.0.0.0" })).toBe(false);
  });

  it("refuses an unknown mode", () => {
    expect(() => jobKeysEnabled({ GTOPT_WEBSERVICE_JOB_KEYS: "maybe" })).toThrow(/invalid/);
  });
});

describe("job keys", () => {
  it("newJobKey returns a random key and its hash", () => {
    const a = newJobKey();
    const b = newJobKey();
    expect(a.key).not.toBe(b.key);
    expect(a.key.length).toBeGreaterThanOrEqual(43);
    expect(a.hash).toBe(hashJobKey(a.key));
    expect(a.hash).toMatch(/^[0-9a-f]{64}$/);
  });

  it("presentedJobKeys splits, trims and bounds the header", () => {
    expect(presentedJobKeys(null)).toEqual([]);
    expect(presentedJobKeys("")).toEqual([]);
    expect(presentedJobKeys(" a , b,,c ")).toEqual(["a", "b", "c"]);
    expect(presentedJobKeys("x".repeat(129))).toEqual([]);
    const many = Array.from({ length: MAX_PRESENTED_KEYS + 10 }, (_, i) => `k${i}`).join(",");
    expect(presentedJobKeys(many)).toHaveLength(MAX_PRESENTED_KEYS);
  });

  it("jobKeyMatches needs a stored hash and a matching key", () => {
    const { key, hash } = newJobKey();
    expect(jobKeyMatches(hash, [key])).toBe(true);
    expect(jobKeyMatches(hash, ["other", key])).toBe(true);
    expect(jobKeyMatches(hash, ["other"])).toBe(false);
    expect(jobKeyMatches(hash, [])).toBe(false);
    expect(jobKeyMatches(undefined, [key])).toBe(false);
  });

  it("jobAccessAllowed is open with keys off and checks keys when on", () => {
    const { key, hash } = newJobKey();
    expect(jobAccessAllowed(undefined, null, {})).toBe(true);
    const on = { GTOPT_WEBSERVICE_JOB_KEYS: "on" };
    expect(jobAccessAllowed(hash, key, on)).toBe(true);
    expect(jobAccessAllowed(hash, "nope", on)).toBe(false);
    expect(jobAccessAllowed(undefined, key, on)).toBe(false);
  });

  it("publicJob drops the key hash", () => {
    const job = { token: "t", status: "pending", keyHash: "h" };
    expect(publicJob(job)).toEqual({ token: "t", status: "pending" });
    const bare: { token: string; keyHash?: string } = { token: "t" };
    expect(publicJob(bare)).toEqual({ token: "t" });
  });
});
