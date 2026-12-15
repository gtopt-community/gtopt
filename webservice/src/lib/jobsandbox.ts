/**
 * Isolation helpers for gtopt jobs started by the webservice.
 *
 *  - `jobEnvironment()`   — the minimal environment a gtopt child gets
 *    (fixed PATH, HOME/TMPDIR inside the job directory,
 *    `GTOPT_CONFIG=/dev/null`, plus an allowlist of solver variables).
 *  - `jobForcedOptions()` — options every job runs with (output and log
 *    directories inside the job, no LP debug dumps, and gtopt's own path
 *    sandbox `--sandbox-root <job dir>`).
 *  - `checkCaseJson()`    — refuses uploaded case JSON whose path-like
 *    options are absolute or climb out of the job directory.
 *  - `checkCaseDir()`     — runs `checkCaseJson()` on every file of an
 *    extracted case that gtopt would read as JSON (`.json`, `.json.gz`,
 *    `.json.zst`); a file it cannot parse, or cannot inspect at all
 *    (`.json.gtseal`), is refused.
 *  - `redactJobTokens()`  — shortens job tokens (UUIDs) in log lines.
 *  - `publicJobError()`   — the job error reported through the API
 *    (exit code only; the solver output stays in the per-job logs).
 *  - `checkExtraArgs()`   — argument allow-list for `GTOPT_EXTRA_ARGS`.
 *  - `jobLimits()` / `jobCommand()` — optional `prlimit` resource limits
 *    and the final (program, argv) pair; never a shell.
 *
 * Pure helpers (no Next.js imports) so jest can cover them directly.
 */

import { promises as fs } from "fs";
import path from "path";
import zlib from "zlib";

// ---------------------------------------------------------------------------
// Environment
// ---------------------------------------------------------------------------

/** PATH given to gtopt (it only spawns gzip/zstd for optional dumps). */
export const JOB_PATH = "/usr/local/bin:/usr/bin:/bin";

/**
 * Variables copied from the webservice environment when set: locale,
 * solver plugin selection and the licence / home variables the commercial
 * solver plugins read.  Extend with `GTOPT_JOB_ENV_PASSTHROUGH`
 * (comma-separated names).
 */
export const JOB_ENV_PASSTHROUGH: readonly string[] = [
  "LANG",
  "LC_ALL",
  "TZ",
  "LD_LIBRARY_PATH",
  "GTOPT_SOLVER",
  "GTOPT_PLUGIN_DIR",
  "GTOPT_THREADS",
  "OMP_NUM_THREADS",
  "CPLEX_STUDIO_DIR",
  "CPLEX_HOME",
  "GRB_LICENSE_FILE",
  "GUROBI_HOME",
  "MINDOPT_HOME",
  "SCIPOPTDIR",
];

/** Environment variable naming extra pass-through variables. */
export const JOB_ENV_PASSTHROUGH_ENV = "GTOPT_JOB_ENV_PASSTHROUGH";

const ENV_NAME_RE = /^[A-Za-z_][A-Za-z0-9_]*$/;

/**
 * Build the environment of a gtopt job.  Secrets of the webservice (API
 * tokens, cloud credentials, ...) are never inherited.
 */
export function jobEnvironment(
  jobDir: string,
  env: Record<string, string | undefined> = process.env
): Record<string, string> {
  const out: Record<string, string> = {
    PATH: JOB_PATH,
    HOME: jobDir,
    TMPDIR: path.join(jobDir, "tmp"),
    // No user / project config file may change how the job runs.
    GTOPT_CONFIG: "/dev/null",
  };
  const extra = (env[JOB_ENV_PASSTHROUGH_ENV] ?? "")
    .split(",")
    .map((s) => s.trim())
    .filter((s) => ENV_NAME_RE.test(s));
  for (const name of [...JOB_ENV_PASSTHROUGH, ...extra]) {
    if (name in out) continue;
    const value = env[name];
    if (value !== undefined && value !== "") out[name] = value;
  }
  return out;
}

// ---------------------------------------------------------------------------
// Forced options
// ---------------------------------------------------------------------------

/**
 * Arguments applied after the case options (they win): output and log
 * directories, no LP debug dumps, and `--sandbox-root <jobDir>` so gtopt
 * itself refuses every file the case reads or writes outside the job
 * directory (defence in depth behind {@link checkCaseDir}).
 */
export function jobForcedOptions(outputDir: string, logDir: string, sandboxRoot: string): string[] {
  return [
    "--set",
    `output_directory=${outputDir}`,
    "--set",
    `log_directory=${logDir}`,
    "--set",
    "lp_debug=false",
    "--sandbox-root",
    sandboxRoot,
  ];
}

// ---------------------------------------------------------------------------
// Case JSON validation
// ---------------------------------------------------------------------------

/** Keys whose string values name files or directories. */
const PATH_KEY_RE = /(^|_)(directory|dir|file|path|files)$/;

/** Largest JSON file `checkCaseDir()` parses (bigger files are refused). */
export const MAX_CASE_JSON_BYTES = 512 * 1024 * 1024;

export type CaseCheck = { ok: true } | { ok: false; error: string };

function unsafePath(value: string): string | null {
  const v = value.trim();
  if (v.includes("\0")) return "contains a NUL character";
  if (v.startsWith("/") || v.startsWith("\\") || /^[A-Za-z]:/.test(v)) {
    return "is an absolute path";
  }
  if (v.startsWith("~")) return "starts with '~'";
  if (v.split(/[\\/]/).some((seg) => seg === "..")) return "contains '..'";
  return null;
}

/**
 * Check an uploaded case document: every string under a path-like key
 * (`*_directory`, `*_dir`, `*_file`, `*_path`) and every whitespace-free
 * string anywhere must stay relative to the job directory.
 */
export function checkCaseJson(doc: unknown, where = "$"): CaseCheck {
  const stack: Array<[unknown, string, string]> = [[doc, where, ""]];
  while (stack.length > 0) {
    const [node, at, key] = stack.pop()!;
    if (typeof node === "string") {
      const pathLike = PATH_KEY_RE.test(key) || !/\s/.test(node);
      const why = pathLike ? unsafePath(node) : null;
      if (why !== null) {
        return { ok: false, error: `${at} ${why}; case paths must stay inside the case` };
      }
    } else if (Array.isArray(node)) {
      node.forEach((v, i) => stack.push([v, `${at}[${i}]`, key]));
    } else if (node !== null && typeof node === "object") {
      for (const [k, v] of Object.entries(node as Record<string, unknown>)) {
        stack.push([v, `${at}.${k}`, k]);
      }
    }
  }
  return { ok: true };
}

/**
 * How gtopt reads a case file name as JSON (`resolve_json_file`,
 * `gtopt_json_io_parse.cpp`): plain, gzip, zstd, or sealed (encrypted).
 * Matched case-insensitively, so the check is never laxer than gtopt.
 */
type JsonKind = "plain" | "gzip" | "zstd" | "sealed";

function jsonKind(name: string): JsonKind | null {
  const n = name.toLowerCase();
  if (n.endsWith(".json")) return "plain";
  if (n.endsWith(".json.gz")) return "gzip";
  if (n.endsWith(".json.zst")) return "zstd";
  if (n.endsWith(".json.gtseal")) return "sealed";
  return null;
}

async function* jsonFiles(dir: string): AsyncGenerator<[string, JsonKind]> {
  for (const entry of await fs.readdir(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      yield* jsonFiles(full);
      continue;
    }
    const kind = jsonKind(entry.name);
    if (kind !== null && entry.isFile()) yield [full, kind];
  }
}

/** The decompressed text of a case JSON file, or an error. */
function decodeCaseJson(raw: Buffer, kind: JsonKind): { text: string } | { error: string } {
  const maxOutputLength = MAX_CASE_JSON_BYTES;
  try {
    switch (kind) {
      case "plain":
        return { text: raw.toString("utf-8") };
      case "gzip":
        return { text: zlib.gunzipSync(raw, { maxOutputLength }).toString("utf-8") };
      case "zstd": {
        const zstd = (zlib as unknown as Record<string, unknown>).zstdDecompressSync as
          | ((b: Buffer, o: { maxOutputLength: number }) => Buffer)
          | undefined;
        if (typeof zstd !== "function") {
          return { error: "is zstd-compressed and this webservice cannot inspect it; upload it as .json or .json.gz" };
        }
        return { text: zstd(raw, { maxOutputLength }).toString("utf-8") };
      }
      case "sealed":
        return { error: "is a sealed (encrypted) planning file, which the webservice cannot inspect" };
    }
  } catch {
    return { error: `does not decompress (or decompresses to more than ${MAX_CASE_JSON_BYTES} bytes)` };
  }
}

/**
 * Run {@link checkCaseJson} on every file below `inputDir` that gtopt
 * would read as JSON.  A file the check cannot parse is refused, never
 * skipped: gtopt reads more than `JSON.parse` (compressed files, `#`
 * comments), so a skipped file could carry paths out of the job.
 */
export async function checkCaseDir(inputDir: string): Promise<CaseCheck> {
  for await (const [file, kind] of jsonFiles(inputDir)) {
    const rel = path.relative(inputDir, file);
    const stat = await fs.stat(file);
    if (stat.size > MAX_CASE_JSON_BYTES) {
      return { ok: false, error: `${rel} is larger than ${MAX_CASE_JSON_BYTES} bytes` };
    }
    const decoded = decodeCaseJson(await fs.readFile(file), kind);
    if ("error" in decoded) {
      return { ok: false, error: `${rel} ${decoded.error}` };
    }
    let doc: unknown;
    try {
      doc = JSON.parse(decoded.text);
    } catch {
      return {
        ok: false,
        error: `${rel} is not plain JSON (no comments); the webservice cannot check its paths`,
      };
    }
    const res = checkCaseJson(doc, rel);
    if (!res.ok) return res;
  }
  return { ok: true };
}

// ---------------------------------------------------------------------------
// Logs and errors
// ---------------------------------------------------------------------------

const UUID_G_RE =
  /\b([0-9a-f]{8})-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b/gi;

/** Replace every job token (UUID) by its first 8 hex digits + `…`. */
export function redactJobTokens(line: string): string {
  return line.replace(UUID_G_RE, "$1…");
}

/** Error text stored in job.json / returned by the status API. */
export function publicJobError(code: number | null, signal?: string | null): string {
  const how = signal ? `was terminated by ${signal}` : `exited with code ${code}`;
  return `gtopt ${how}; see the job logs (GET /api/jobs/<token>/logs)`;
}

// ---------------------------------------------------------------------------
// Extra arguments (GTOPT_EXTRA_ARGS) allow-list
// ---------------------------------------------------------------------------

/** Environment variable with extra gtopt arguments (whitespace separated). */
export const EXTRA_ARGS_ENV = "GTOPT_EXTRA_ARGS";

/**
 * `allowlist` (default): every extra argument must be a known gtopt flag
 * that changes neither paths nor commands; `any`: pass them unchecked
 * (the behaviour before the allow-list, for trusted operators only).
 */
export const EXTRA_ARGS_POLICY_ENV = "GTOPT_EXTRA_ARGS_POLICY";

/**
 * Allowed gtopt flags: `true` = takes a value (`--flag v` or `--flag=v`),
 * `false` = a switch (an inline `=value` is still accepted).  Flags that
 * name files or directories (`--lp-file`, `--json-file`, `--trace-log`,
 * `--config`, `--*-directory`, `--lp-debug`, ...) are absent on purpose.
 */
export const EXTRA_ARGS_ALLOWED: Readonly<Record<string, boolean>> = {
  "--write-out": true,
  "--solver": true,
  "--threads": true,
  "--algorithm": true,
  "--use-single-bus": false,
  "--use-kirchhoff": false,
  "--no-mip": false,
  "--no-scale": false,
  "--lp-reduction": false,
  "--no-lp-reduction": false,
  "--allow-oversupply": false,
  "--mip-gap": true,
  "--time-limit": true,
  "--memory-limit": true,
  "--memory-quota": true,
  "--memory-saving": true,
  "--cpu-factor": true,
  "--cpu-quota": true,
  "--build-mode": true,
  "--pricing-mode": true,
  "--price-convention": true,
  "--constraint-mode": true,
  "--sddp-max-iterations": true,
  "--sddp-min-iterations": true,
  "--sddp-convergence-tol": true,
  "--sddp-num-apertures": true,
  "--aperture-chunk-mode": true,
  "--aperture-chunk-size": true,
  "--input-format": true,
  "--output-format": true,
  "--output-compression": true,
  "--redact-paths": false,
  "--quiet": false,
  "--verbose": false,
  "--set": true,
};

/** Short aliases of allowed long flags. */
const SHORT_FLAGS: Readonly<Record<string, string>> = {
  "-t": "--threads",
  "-a": "--algorithm",
  "-b": "--use-single-bus",
  "-k": "--use-kirchhoff",
  "-F": "--input-format",
  "-f": "--output-format",
  "-C": "--output-compression",
  "-q": "--quiet",
  "-v": "--verbose",
};

/** `--set` keys that are refused: debug dumps and file-writing options. */
const DENIED_SET_LEAVES = new Set([
  "lp_debug",
  "lp_debug_passes",
  "lp_error",
  "lp_file",
  "lp_scales",
  "trace_log",
  "fcut_log",
  "json_file",
]);

/** A `--set` value: no path separators, no NUL, no leading `~`. */
const SAFE_SET_VALUE_RE = /^[A-Za-z0-9_.,:+@%=-]*$/;

export type ArgsCheck =
  | { ok: true; args: string[] }
  | { ok: false; error: string };

function checkSetAssignment(assign: string): string | null {
  const eq = assign.indexOf("=");
  if (eq <= 0) return `--set ${assign}: expected key=value`;
  const key = assign.slice(0, eq);
  const value = assign.slice(eq + 1);
  if (!/^[A-Za-z0-9_.]+$/.test(key)) return `--set ${key}: invalid key`;
  const leaf = key.split(".").pop() ?? key;
  if (PATH_KEY_RE.test(leaf) || DENIED_SET_LEAVES.has(leaf)) {
    return `--set ${key}: path or debug options are not allowed`;
  }
  if (!SAFE_SET_VALUE_RE.test(value)) return `--set ${key}: value not allowed`;
  return null;
}

/** Split `GTOPT_EXTRA_ARGS` (whitespace separated, no quoting). */
export function splitExtraArgs(raw: string | undefined): string[] {
  return (raw ?? "").split(/\s+/).filter((s) => s.length > 0);
}

/**
 * Check extra gtopt arguments against {@link EXTRA_ARGS_ALLOWED}.  Returns
 * the arguments unchanged when they are all allowed (or the policy is
 * `any`), otherwise the first offending argument.
 */
export function checkExtraArgs(
  args: readonly string[],
  env: Record<string, string | undefined> = process.env
): ArgsCheck {
  const policy = (env[EXTRA_ARGS_POLICY_ENV] ?? "allowlist").trim().toLowerCase();
  if (policy === "any") return { ok: true, args: [...args] };
  if (policy !== "allowlist" && policy !== "") {
    return { ok: false, error: `${EXTRA_ARGS_POLICY_ENV}=${policy} is invalid (allowlist|any)` };
  }
  for (let i = 0; i < args.length; i++) {
    const arg = args[i];
    const eq = arg.indexOf("=");
    const rawName = arg.startsWith("--") && eq > 0 ? arg.slice(0, eq) : arg;
    const name = SHORT_FLAGS[rawName] ?? rawName;
    if (!Object.prototype.hasOwnProperty.call(EXTRA_ARGS_ALLOWED, name)) {
      return { ok: false, error: `extra argument '${arg}' is not allowed` };
    }
    let value: string | null = null;
    if (rawName !== arg) {
      value = arg.slice(eq + 1);
    } else if (EXTRA_ARGS_ALLOWED[name]) {
      if (i + 1 >= args.length) {
        return { ok: false, error: `extra argument '${arg}' needs a value` };
      }
      value = args[++i];
    }
    if (value === null) continue;
    if (name === "--set") {
      const why = checkSetAssignment(value);
      if (why !== null) return { ok: false, error: why };
    } else if (!SAFE_SET_VALUE_RE.test(value) || value.startsWith("--")) {
      return { ok: false, error: `value '${value}' of ${name} is not allowed` };
    }
  }
  return { ok: true, args: [...args] };
}

// ---------------------------------------------------------------------------
// Resource limits (prlimit)
// ---------------------------------------------------------------------------

/** Per-job resource limits; all unset by default (no limit). */
export const JOB_LIMIT_ENVS = {
  /** RLIMIT_AS (bytes of address space). */
  memory: "GTOPT_JOB_MAX_MEMORY_BYTES",
  /** RLIMIT_CPU (CPU seconds, summed over all threads). */
  cpu: "GTOPT_JOB_MAX_CPU_SECONDS",
  /** RLIMIT_FSIZE (largest file the job may write, bytes). */
  fsize: "GTOPT_JOB_MAX_FILE_BYTES",
  /** RLIMIT_NPROC (processes / threads of the job user). */
  nproc: "GTOPT_JOB_MAX_PROCESSES",
} as const;

/** prlimit binary (util-linux); `GTOPT_PRLIMIT` overrides the path. */
export const DEFAULT_PRLIMIT = "/usr/bin/prlimit";

const PRLIMIT_FLAGS: Readonly<Record<keyof typeof JOB_LIMIT_ENVS, string>> = {
  memory: "--as",
  cpu: "--cpu",
  fsize: "--fsize",
  nproc: "--nproc",
};

export type LimitsCheck =
  | { ok: true; prlimitArgs: string[] }
  | { ok: false; error: string };

/** `prlimit` options for the configured limits (empty when none is set). */
export function jobLimits(
  env: Record<string, string | undefined> = process.env
): LimitsCheck {
  const out: string[] = [];
  for (const [what, name] of Object.entries(JOB_LIMIT_ENVS) as Array<
    [keyof typeof JOB_LIMIT_ENVS, string]
  >) {
    const raw = (env[name] ?? "").trim();
    if (raw === "") continue;
    if (!/^[1-9][0-9]*$/.test(raw)) {
      return { ok: false, error: `${name}=${raw} must be a positive integer` };
    }
    out.push(`${PRLIMIT_FLAGS[what]}=${raw}`);
  }
  return { ok: true, prlimitArgs: out };
}

export interface JobCommand {
  /** Program to execute (gtopt, or prlimit wrapping it). */
  program: string;
  /** Its argument vector. */
  args: string[];
}

/**
 * The (program, args) pair that runs a job: the validated system file,
 * the allowed extra arguments and the forced options, wrapped in
 * `prlimit --as=... -- gtopt ...` when limits are configured.
 */
export function jobCommand(
  gtoptBin: string,
  systemFileArg: string,
  outputDir: string,
  logDir: string,
  sandboxRoot: string,
  env: Record<string, string | undefined> = process.env
): { ok: true; command: JobCommand } | { ok: false; error: string } {
  const extra = checkExtraArgs(splitExtraArgs(env[EXTRA_ARGS_ENV]), env);
  if (!extra.ok) return extra;
  const limits = jobLimits(env);
  if (!limits.ok) return limits;
  const gtoptArgs = [systemFileArg, ...extra.args, ...jobForcedOptions(outputDir, logDir, sandboxRoot)];
  if (limits.prlimitArgs.length === 0) {
    return { ok: true, command: { program: gtoptBin, args: gtoptArgs } };
  }
  const prlimit = (env.GTOPT_PRLIMIT ?? "").trim() || DEFAULT_PRLIMIT;
  return {
    ok: true,
    command: { program: prlimit, args: [...limits.prlimitArgs, "--", gtoptBin, ...gtoptArgs] },
  };
}
