import { NextRequest, NextResponse } from "next/server";
import { getAuthorizedJob, getJobMonitorData } from "@/lib/jobs";
import { createLogger } from "@/lib/logger";
import { JOB_KEY_HEADER } from "@/lib/jobaccess";

const log = createLogger("api/jobs/token/monitor");

export const dynamic = "force-dynamic";

// GET /api/jobs/[token]/monitor - Read solver monitor status JSON
export async function GET(
  request: NextRequest,
  { params }: { params: Promise<{ token: string }> }
) {
  const { token } = await params;

  const job = await getAuthorizedJob(token, request.headers.get(JOB_KEY_HEADER));
  if (!job) {
    log.warn(`GET /api/jobs/${token}/monitor: job not found`);
    return NextResponse.json({ error: "Job not found" }, { status: 404 });
  }

  const data = await getJobMonitorData(token);
  if (!data) {
    // Return a minimal "not-yet-available" response while the solver is warming up
    return NextResponse.json(
      { status: job.status, available: false },
      { status: 200 }
    );
  }

  log.info(
    `GET /api/jobs/${token}/monitor: status=${data["status"]} solver=${data["_solver_type"]}`
  );
  return NextResponse.json({ ...data, available: true, job_status: job.status });
}
