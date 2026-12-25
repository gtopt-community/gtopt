// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * DNS-rebinding guard for GUI Plus.
 *
 * GUI Plus forwards `/flask/*` to the Flask guiservice through a Next.js
 * rewrite, and Next.js rewrites to an external URL with `changeOrigin`: the
 * Host header Flask sees is the target's (`localhost:5001`), so Flask's own
 * Host allow-list never sees the browser's Host.  A page on `evil.example`
 * that re-resolves to 127.0.0.1 (DNS rebinding) is same-origin with GUI Plus
 * and may add the `X-GTOpt-GUI` header, so it would reach every Flask API
 * (cases, results, solve, shutdown).  The check therefore runs here, on the
 * browser's Host header, with the same rules as the Flask service:
 *
 *  - loopback names (`localhost`, `127.0.0.0/8`, `[::1]`), any port;
 *  - the concrete bind address in `HOST` (not `0.0.0.0` / `::`);
 *  - every `host` / `host:port` listed in `GTOPT_GUI_ALLOWED_HOSTS`.
 *
 * Pure helper (no Next.js imports) so vitest can cover it.
 */

export const ALLOWED_HOSTS_ENV = 'GTOPT_GUI_ALLOWED_HOSTS';

/** Split a Host header into (lower-case hostname, port or ''). */
export function splitHost(host: string): [string, string] {
  const h = host.trim().toLowerCase();
  if (h.startsWith('[')) {
    const end = h.indexOf(']');
    if (end < 0) return [h, ''];
    const rest = h.slice(end + 1);
    return [h.slice(0, end + 1), rest.startsWith(':') ? rest.slice(1) : ''];
  }
  const colon = h.lastIndexOf(':');
  if (colon > 0 && h.indexOf(':') === colon) return [h.slice(0, colon), h.slice(colon + 1)];
  return [h, ''];
}

/** True when `hostname` (no port) names the loopback interface. */
export function isLoopbackHostname(hostname: string): boolean {
  const h = hostname.trim().toLowerCase();
  if (h === 'localhost' || h === '[::1]' || h === '::1') return true;
  return /^127\.\d{1,3}\.\d{1,3}\.\d{1,3}$/.test(h);
}

/** May a request carrying this Host header be served? */
export function hostAllowed(
  hostHeader: string | null | undefined,
  env: Record<string, string | undefined> = process.env,
): boolean {
  if (!hostHeader || hostHeader.trim() === '') return false;
  const value = hostHeader.trim().toLowerCase();
  const [hostname] = splitHost(value);
  if (isLoopbackHostname(hostname)) return true;
  const bind = (env.HOST ?? '').trim().toLowerCase();
  if (bind !== '' && bind !== '0.0.0.0' && bind !== '::' && bind !== '[::]') {
    if (hostname === bind || hostname === `[${bind}]`) return true;
  }
  for (const item of (env[ALLOWED_HOSTS_ENV] ?? '').split(',')) {
    const entry = item.trim().toLowerCase();
    if (entry === '') continue;
    if (entry === value) return true;
    if (!splitHost(entry)[1] && entry === hostname) return true;
  }
  return false;
}
