import { NextRequest, NextResponse } from "next/server";
import { getAuthorizedJob, killJob, softStopJob, stopJob } from "@/lib/jobs";
import { createLogger } from "@/lib/logger";
import { JOB_KEY_HEADER } from "@/lib/jobaccess";

const log = createLogger("api/jobs/token/stop");

export const dynamic = "force-dynamic";

// POST /api/jobs/[token]/stop - Stop a running job
//
// Query parameters:
//   mode=soft  (default) — Write the monitoring API stop-request file
//              (sddp_stop_request.json) in the job output directory.  The SDDP
//              solver checks both the legacy sentinel file and this file at the
//              start of each iteration; when found it finishes the iteration,
//              saves all accumulated Benders cuts, and exits normally.
//              For the monolithic solver use mode=force instead.
//   mode=force — Send one SIGTERM: gtopt's graceful "save and stop" (cuts,
//              outputs, status "stopped", exit 4).  A second request makes it
//              a fast stop (exit 5), a third an immediate exit (exit 6).
//   mode=kill  — Send SIGKILL (last resort: nothing more is saved).
export async function POST(
  request: NextRequest,
  { params }: { params: Promise<{ token: string }> }
) {
  const { token } = await params;
  const { searchParams } = request.nextUrl;
  const mode = searchParams.get("mode") ?? "soft";

  const job = await getAuthorizedJob(token, request.headers.get(JOB_KEY_HEADER));
  if (!job) {
    log.warn(`POST /api/jobs/${token}/stop: job not found`);
    return NextResponse.json({ error: "Job not found" }, { status: 404 });
  }

  if (job.status !== "running") {
    log.info(
      `POST /api/jobs/${token}/stop: job is not running (status=${job.status})`
    );
    return NextResponse.json(
      { message: `Job is not running (status: ${job.status})`, stopped: false },
      { status: 200 }
    );
  }

  if (mode === "force") {
    // Graceful stop request: one SIGTERM (gtopt counts them)
    const signaled = await stopJob(token);
    log.info(`POST /api/jobs/${token}/stop(force): signaled=${signaled}`);
    return NextResponse.json({
      mode: "force",
      message: signaled
        ? "SIGTERM sent: gtopt saves cuts and outputs, then stops"
        : "Job process not found (may have already exited)",
      stopped: signaled,
    });
  }

  if (mode === "kill") {
    const killed = await killJob(token);
    log.info(`POST /api/jobs/${token}/stop(kill): signaled=${killed}`);
    return NextResponse.json({
      mode: "kill",
      message: killed
        ? "SIGKILL sent to job process"
        : "Job process not found (may have already exited)",
      stopped: killed,
    });
  }

  if (mode !== "soft") {
    return NextResponse.json(
      {
        error: `Invalid mode "${mode}". Accepted values: "soft", "force", "kill"`,
      },
      { status: 400 }
    );
  }

  // Soft stop: write the monitoring API stop-request file.
  // The SDDP solver checks this file (and the legacy sentinel) at the start of
  // each iteration.  When found it completes the iteration, saves cuts, and exits.
  const requestWritten = await softStopJob(token);
  log.info(
    `POST /api/jobs/${token}/stop(soft): requestWritten=${requestWritten}`
  );
  return NextResponse.json({
    mode: "soft",
    message: requestWritten
      ? "Stop request written — solver will stop gracefully after the current iteration"
      : "Could not write stop-request file (output directory not ready yet)",
    stopped: requestWritten,
  });
}
