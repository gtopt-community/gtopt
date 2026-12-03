/**
 * Job-key access through src/lib/jobs.ts (createJob / getAuthorizedJob /
 * listJobs) and private job directories.
 */

import { promises as fs } from "fs";
import * as os from "os";
import * as path from "path";

const dataDir = path.join(os.tmpdir(), `gtopt-ws-jobaccess-${process.pid}`);
process.env.GTOPT_DATA_DIR = dataDir;

import { createJob, ensureDataDir, getAuthorizedJob, getJobDir, listJobs } from "../jobs";
import { newJobKey } from "../jobaccess";

describe("job keys through jobs.ts", () => {
  const saved = process.env.GTOPT_WEBSERVICE_JOB_KEYS;

  afterEach(() => {
    if (saved === undefined) delete process.env.GTOPT_WEBSERVICE_JOB_KEYS;
    else process.env.GTOPT_WEBSERVICE_JOB_KEYS = saved;
  });

  afterAll(async () => {
    await fs.rm(dataDir, { recursive: true, force: true });
  });

  it("creates private job directories", async () => {
    await ensureDataDir();
    const job = await createJob("case.json");
    const st = await fs.stat(getJobDir(job.token));
    expect(st.mode & 0o077).toBe(0);
    const jf = await fs.stat(path.join(getJobDir(job.token), "job.json"));
    expect(jf.mode & 0o077).toBe(0);
  });

  it("only the key holder sees a keyed job", async () => {
    process.env.GTOPT_WEBSERVICE_JOB_KEYS = "on";
    const mine = newJobKey();
    const theirs = newJobKey();
    const a = await createJob("a.json", mine.hash);
    const b = await createJob("b.json", theirs.hash);
    expect(a.keyHash).toBe(mine.hash);

    expect(await getAuthorizedJob(a.token, mine.key)).not.toBeNull();
    expect(await getAuthorizedJob(a.token, theirs.key)).toBeNull();
    expect(await getAuthorizedJob(a.token, null)).toBeNull();

    const listed = (await listJobs(mine.key)).map((j) => j.token);
    expect(listed).toContain(a.token);
    expect(listed).not.toContain(b.token);
    const both = (await listJobs(`${mine.key},${theirs.key}`)).map((j) => j.token);
    expect(both).toEqual(expect.arrayContaining([a.token, b.token]));
    expect(await listJobs(null)).toEqual([]);
  });

  it("keys off: every job is visible", async () => {
    process.env.GTOPT_WEBSERVICE_JOB_KEYS = "off";
    const k = newJobKey();
    const c = await createJob("c.json", k.hash);
    expect(await getAuthorizedJob(c.token, null)).not.toBeNull();
    expect((await listJobs()).map((j) => j.token)).toContain(c.token);
  });

  it("an invalid job token is never found", async () => {
    expect(await getAuthorizedJob("../../etc", null)).toBeNull();
  });
});
