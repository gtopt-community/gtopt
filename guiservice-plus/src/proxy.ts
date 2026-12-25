// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
import { NextResponse } from 'next/server';
import type { NextRequest } from 'next/server';
import { ALLOWED_HOSTS_ENV, hostAllowed } from '@/lib/host-guard';

/**
 * Reject requests whose Host header does not name this service (DNS
 * rebinding), before any page or the `/flask/*` rewrite to the Flask
 * guiservice runs; see `lib/host-guard.ts`.
 */
export function proxy(request: NextRequest) {
  if (!hostAllowed(request.headers.get('host'))) {
    return NextResponse.json(
      {
        error:
          'Host not allowed; add it to ' +
          `${ALLOWED_HOSTS_ENV} if this is a trusted name for this service`,
      },
      { status: 403 },
    );
  }
  return NextResponse.next();
}

export const config = {
  matcher: ['/:path*'],
};
