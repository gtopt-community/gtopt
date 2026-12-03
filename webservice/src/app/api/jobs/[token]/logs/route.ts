import { NextRequest, NextResponse } from "next/server";
import { getAuthorizedJob, getJobLogs } from "@/lib/jobs";
import { createLogger } from "@/lib/logger";
import { JOB_KEY_HEADER } from "@/lib/jobaccess";

const log = createLogger("api/jobs/logs");

export const dynamic = "force-dynamic";

// GET /api/jobs/[token]/logs - Retrieve stdout/stderr for a job
export async function GET(
  request: NextRequest,
  { params }: { params: Promise<{ token: string }> }
) {
  const startTime = Date.now();
  const { token } = await params;
  log.info(`GET /api/jobs/${token}/logs: request received`);
  const job = await getAuthorizedJob(token, request.headers.get(JOB_KEY_HEADER));

  if (!job) {
    log.warn(`GET /api/jobs/${token}/logs: job not found (${Date.now() - startTime}ms)`);
    return NextResponse.json({ error: "Job not found" }, { status: 404 });
  }

  const logs = await getJobLogs(token);

  const stdoutLen = logs?.stdout?.length ?? 0;
  const stderrLen = logs?.stderr?.length ?? 0;
  log.info(`GET /api/jobs/${token}/logs: returning logs (stdout=${stdoutLen} bytes, stderr=${stderrLen} bytes) in ${Date.now() - startTime}ms`);
  return NextResponse.json({
    token,
    status: job.status,
    stdout: logs?.stdout ?? "",
    stderr: logs?.stderr ?? "",
  });
}
