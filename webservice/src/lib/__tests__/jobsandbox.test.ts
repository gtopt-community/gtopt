/**
 * Unit tests for src/lib/jobsandbox.ts — job environment, forced options,
 * case-path checks, log redaction and public job errors.
 */

import { promises as fs } from "fs";
import * as os from "os";
import * as path from "path";
import * as zlib from "zlib";
import {
  JOB_PATH,
  JOB_ENV_PASSTHROUGH_ENV,
  MAX_CASE_JSON_BYTES,
  checkCaseDir,
  checkCaseJson,
  jobEnvironment,
  jobForcedOptions,
  publicJobError,
  redactJobTokens,
} from "../jobsandbox";

describe("jobEnvironment", () => {
  it("starts from a minimal environment", () => {
    const env = jobEnvironment("/data/jobs/x", {
      PATH: "/evil:/usr/bin",
      HOME: "/home/someone",
      GTOPT_WEBSERVICE_API_TOKEN: "secret",
      AWS_SECRET_ACCESS_KEY: "k",
      GTOPT_CONFIG: "/home/someone/.gtopt.conf",
      LANG: "C.UTF-8",
      GTOPT_SOLVER: "highs",
    });
    expect(env.PATH).toBe(JOB_PATH);
    expect(env.HOME).toBe("/data/jobs/x");
    expect(env.TMPDIR).toBe(path.join("/data/jobs/x", "tmp"));
    expect(env.GTOPT_CONFIG).toBe("/dev/null");
    expect(env.LANG).toBe("C.UTF-8");
    expect(env.GTOPT_SOLVER).toBe("highs");
    expect(env.GTOPT_WEBSERVICE_API_TOKEN).toBeUndefined();
    expect(env.AWS_SECRET_ACCESS_KEY).toBeUndefined();
  });

  it("honours the extra pass-through list but never overrides fixed vars", () => {
    const env = jobEnvironment("/j", {
      [JOB_ENV_PASSTHROUGH_ENV]: "MY_LICENSE, bad-name ,PATH,EMPTY",
      MY_LICENSE: "srv@host",
      PATH: "/evil",
      EMPTY: "",
    });
    expect(env.MY_LICENSE).toBe("srv@host");
    expect(env.PATH).toBe(JOB_PATH);
    expect(env.EMPTY).toBeUndefined();
    expect(Object.keys(env)).not.toContain("bad-name");
  });

  it("defaults to process.env", () => {
    expect(jobEnvironment("/j").GTOPT_CONFIG).toBe("/dev/null");
  });
});

describe("jobForcedOptions", () => {
  it("pins output, log directory, disables LP debug and sandboxes the job", () => {
    expect(jobForcedOptions("/o", "/l", "/j")).toEqual([
      "--set",
      "output_directory=/o",
      "--set",
      "log_directory=/l",
      "--set",
      "lp_debug=false",
      "--sandbox-root",
      "/j",
    ]);
  });
});

describe("checkCaseJson", () => {
  it("accepts relative paths and ordinary values", () => {
    const doc = {
      options: {
        input_directory: "input",
        output_directory: "out/run1",
        sddp_options: { cut_directory: "cuts", cuts_input_file: "cuts/x.csv" },
        description: "Case with / slashes and .. dots in prose",
      },
      system: { generator_array: [{ name: "g1", pmax: 10, profile: "solar" }] },
      flag: true,
      n: null,
    };
    expect(checkCaseJson(doc)).toEqual({ ok: true });
  });

  it.each([
    [{ options: { log_directory: "/var/tmp/x" } }, "absolute"],
    [{ options: { output_directory: "../../elsewhere" } }, ".."],
    [{ options: { cut_directory: "C:\\x" } }, "absolute"],
    [{ options: { x_file: "~/x" } }, "~"],
    [{ options: { x_path: "a\0b" } }, "NUL"],
    [{ system: { demand_array: [{ lmax: "../secret" }] } }, ".."],
    [{ options: { input_directory: "\\\\host\\share" } }, "absolute"],
  ])("rejects unsafe value %#", (doc, needle) => {
    const res = checkCaseJson(doc);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain(needle);
  });

  it("reports where the offending value is", () => {
    const res = checkCaseJson({ a: [{ b_file: "/etc/x" }] }, "case.json");
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain("case.json.a[0].b_file");
  });

  it("ignores prose with spaces outside path keys", () => {
    expect(checkCaseJson({ note: "see ../docs for details" })).toEqual({ ok: true });
  });
});

describe("checkCaseDir", () => {
  let dir: string;
  beforeEach(async () => {
    dir = await fs.mkdtemp(path.join(os.tmpdir(), "gtopt-casecheck-"));
  });
  afterEach(async () => {
    await fs.rm(dir, { recursive: true, force: true });
  });

  it("accepts a clean case and skips non-JSON files", async () => {
    await fs.mkdir(path.join(dir, "sub"));
    await fs.writeFile(path.join(dir, "case.json"), JSON.stringify({ options: { input_directory: "sub" } }));
    await fs.writeFile(path.join(dir, "sub", "data.csv"), "a,b\n");
    await fs.writeFile(path.join(dir, "sub", "notes.txt"), "{not json");
    expect(await checkCaseDir(dir)).toEqual({ ok: true });
  });

  it("refuses a .json file JSON.parse rejects (gtopt reads # comments)", async () => {
    await fs.mkdir(path.join(dir, "sub"));
    await fs.writeFile(
      path.join(dir, "sub", "broken.JSON"),
      '# comment\n{"options": {"output_directory": "/etc"}}'
    );
    const res = await checkCaseDir(dir);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain("not plain JSON");
  });

  const unsafe = JSON.stringify({ options: { output_directory: "/etc/x" } });
  const safe = JSON.stringify({ options: { input_directory: "sub" } });

  it("inspects gzip-compressed case files", async () => {
    await fs.writeFile(path.join(dir, "ok.json.gz"), zlib.gzipSync(safe));
    expect(await checkCaseDir(dir)).toEqual({ ok: true });
    await fs.writeFile(path.join(dir, "case.json.gz"), zlib.gzipSync(unsafe));
    const res = await checkCaseDir(dir);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain("absolute path");
  });

  it("inspects zstd-compressed case files", async () => {
    const z = zlib as unknown as { zstdCompressSync?: (b: string) => Buffer };
    if (typeof z.zstdCompressSync !== "function") {
      await fs.writeFile(path.join(dir, "case.json.zst"), Buffer.from("x"));
      const res = await checkCaseDir(dir);
      expect(res.ok).toBe(false);
      return;
    }
    await fs.writeFile(path.join(dir, "ok.json.zst"), z.zstdCompressSync(safe));
    expect(await checkCaseDir(dir)).toEqual({ ok: true });
    await fs.writeFile(path.join(dir, "case.JSON.ZST"), z.zstdCompressSync(unsafe));
    const res = await checkCaseDir(dir);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain("absolute path");
  });

  it("refuses compressed files that do not decompress", async () => {
    await fs.writeFile(path.join(dir, "case.json.gz"), Buffer.from("not gzip"));
    const res = await checkCaseDir(dir);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain("does not decompress");
  });

  it("refuses compressed files that are not JSON", async () => {
    await fs.writeFile(path.join(dir, "case.json.gz"), zlib.gzipSync("{not json"));
    const res = await checkCaseDir(dir);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain("not plain JSON");
  });

  it("refuses sealed planning files it cannot inspect", async () => {
    await fs.writeFile(path.join(dir, "case.json.gtseal"), Buffer.from("sealed"));
    const res = await checkCaseDir(dir);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain("sealed");
  });

  it("rejects an unsafe nested JSON file", async () => {
    await fs.mkdir(path.join(dir, "sub"));
    await fs.writeFile(path.join(dir, "sub", "extra.json"), JSON.stringify({ options: { log_directory: "/tmp/x" } }));
    const res = await checkCaseDir(dir);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain(path.join("sub", "extra.json"));
  });

  it("rejects an oversized JSON file", async () => {
    const big = path.join(dir, "big.json");
    const fh = await fs.open(big, "w");
    await fh.truncate(MAX_CASE_JSON_BYTES + 1);
    await fh.close();
    const res = await checkCaseDir(dir);
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toContain("larger than");
  });
});

describe("redactJobTokens / publicJobError", () => {
  it("shortens UUIDs", () => {
    const line = "Job 0f1e2d3c-4b5a-6978-8a9b-0c1d2e3f4a5b: started, other 0F1E2D3C-4B5A-6978-8A9B-0C1D2E3F4A5B";
    const out = redactJobTokens(line);
    expect(out).toBe("Job 0f1e2d3c…: started, other 0F1E2D3C…");
  });

  it("reports exit code or signal only", () => {
    expect(publicJobError(3)).toContain("exited with code 3");
    expect(publicJobError(null, "SIGKILL")).toContain("terminated by SIGKILL");
  });
});

// ---------------------------------------------------------------------------
// Extra-argument allow-list, resource limits, job command
// ---------------------------------------------------------------------------

import {
  DEFAULT_PRLIMIT,
  EXTRA_ARGS_ALLOWED,
  checkExtraArgs,
  jobCommand,
  jobLimits,
  splitExtraArgs,
} from "../jobsandbox";

describe("checkExtraArgs", () => {
  const ok = (args: string[]) => expect(checkExtraArgs(args, {})).toEqual({ ok: true, args });
  const bad = (args: string[], msg: RegExp) => {
    const res = checkExtraArgs(args, {});
    expect(res.ok).toBe(false);
    if (!res.ok) expect(res.error).toMatch(msg);
  };

  it("accepts allowed flags in both value forms", () => {
    ok([]);
    ok(["--write-out", "all"]);
    ok(["--write-out=sol,dual"]);
    ok(["--solver", "highs", "-t", "4", "--use-single-bus"]);
    ok(["--use-kirchhoff=false", "--aperture-chunk-size", "-1"]);
    ok(["--sddp-convergence-tol", "1e-5", "--quiet"]);
    ok(["--set", "sddp_options.max_iterations=5"]);
    ok(["--set=solver_options.threads=2"]);
  });

  it("refuses flags that are not on the list", () => {
    bad(["--lp-file", "x"], /not allowed/);
    bad(["--json-file=out.json"], /not allowed/);
    bad(["--config", "/etc/x"], /not allowed/);
    bad(["--log-directory", "/tmp"], /not allowed/);
    bad(["--lp-debug"], /not allowed/);
    bad(["-T"], /not allowed/);
    bad(["case.json"], /not allowed/);
  });

  it("refuses a missing value and unsafe values", () => {
    bad(["--solver"], /needs a value/);
    bad(["--solver", "/opt/evil.so"], /not allowed/);
    bad(["--solver", "--lp-file"], /not allowed/);
    bad(["--threads=~"], /not allowed/);
  });

  it("refuses path, debug and malformed --set assignments", () => {
    bad(["--set", "output_directory=x"], /path or debug/);
    bad(["--set", "sddp_options.cut_directory=x"], /path or debug/);
    bad(["--set", "lp_debug=true"], /path or debug/);
    bad(["--set", "sddp_options.fcut_log=true"], /path or debug/);
    bad(["--set", "noequals"], /key=value/);
    bad(["--set", "a b=1"], /invalid key/);
    bad(["--set", "method=../x"], /value not allowed/);
  });

  it("every allow-listed flag is a long option", () => {
    for (const name of Object.keys(EXTRA_ARGS_ALLOWED)) {
      expect(name.startsWith("--")).toBe(true);
    }
  });

  it("policy any passes everything; an unknown policy is an error", () => {
    expect(checkExtraArgs(["--lp-file", "/x"], { GTOPT_EXTRA_ARGS_POLICY: "any" })).toEqual({
      ok: true,
      args: ["--lp-file", "/x"],
    });
    const res = checkExtraArgs([], { GTOPT_EXTRA_ARGS_POLICY: "loose" });
    expect(res.ok).toBe(false);
    expect(checkExtraArgs(["--quiet"], { GTOPT_EXTRA_ARGS_POLICY: "" }).ok).toBe(true);
  });

  it("splitExtraArgs splits on whitespace", () => {
    expect(splitExtraArgs(undefined)).toEqual([]);
    expect(splitExtraArgs("  --write-out   all \n")).toEqual(["--write-out", "all"]);
  });
});

describe("jobLimits", () => {
  it("is empty by default", () => {
    expect(jobLimits({})).toEqual({ ok: true, prlimitArgs: [] });
  });

  it("maps every limit to a prlimit option", () => {
    expect(
      jobLimits({
        GTOPT_JOB_MAX_MEMORY_BYTES: "1000",
        GTOPT_JOB_MAX_CPU_SECONDS: "60",
        GTOPT_JOB_MAX_FILE_BYTES: "2000",
        GTOPT_JOB_MAX_PROCESSES: " 64 ",
      })
    ).toEqual({ ok: true, prlimitArgs: ["--as=1000", "--cpu=60", "--fsize=2000", "--nproc=64"] });
  });

  it("refuses non-positive or non-numeric limits", () => {
    for (const v of ["0", "-1", "1e9", "10G", "x"]) {
      expect(jobLimits({ GTOPT_JOB_MAX_CPU_SECONDS: v }).ok).toBe(false);
    }
  });
});

describe("jobCommand", () => {
  it("runs gtopt directly without limits", () => {
    const res = jobCommand("/bin/gtopt", "case.json", "/j/out", "/j/logs", "/j", {
      GTOPT_EXTRA_ARGS: "--write-out all",
    });
    expect(res).toEqual({
      ok: true,
      command: {
        program: "/bin/gtopt",
        args: ["case.json", "--write-out", "all", ...jobForcedOptions("/j/out", "/j/logs", "/j")],
      },
    });
  });

  it("wraps gtopt in prlimit when limits are set", () => {
    const res = jobCommand("/bin/gtopt", "case.json", "/o", "/l", "/j", {
      GTOPT_JOB_MAX_MEMORY_BYTES: "1024",
    });
    expect(res.ok).toBe(true);
    if (res.ok) {
      expect(res.command.program).toBe(DEFAULT_PRLIMIT);
      expect(res.command.args.slice(0, 4)).toEqual(["--as=1024", "--", "/bin/gtopt", "case.json"]);
    }
    const custom = jobCommand("/bin/gtopt", "c.json", "/o", "/l", "/j", {
      GTOPT_JOB_MAX_CPU_SECONDS: "5",
      GTOPT_PRLIMIT: "/opt/prlimit",
    });
    expect(custom.ok && custom.command.program).toBe("/opt/prlimit");
  });

  it("propagates argument and limit errors", () => {
    expect(jobCommand("g", "c", "o", "l", "j", { GTOPT_EXTRA_ARGS: "--lp-file x" }).ok).toBe(false);
    expect(jobCommand("g", "c", "o", "l", "j", { GTOPT_JOB_MAX_CPU_SECONDS: "x" }).ok).toBe(false);
  });
});
