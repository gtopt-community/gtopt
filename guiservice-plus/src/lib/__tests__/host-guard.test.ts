import { describe, expect, it } from 'vitest';
import { hostAllowed, splitHost } from '@/lib/host-guard';

describe('hostAllowed (DNS-rebinding guard)', () => {
  it('accepts loopback names on any port', () => {
    for (const h of ['localhost:3001', '127.0.0.1:3001', '127.0.0.2', '[::1]:3001', 'LOCALHOST']) {
      expect(hostAllowed(h, {})).toBe(true);
    }
  });

  it('rejects foreign names, empty and missing Host headers', () => {
    for (const h of ['evil.example:3001', 'evil.example', 'localhost.evil.example', '0.0.0.0:3001', '', null]) {
      expect(hostAllowed(h, {})).toBe(false);
    }
  });

  it('accepts the concrete bind address but not a wildcard one', () => {
    expect(hostAllowed('192.168.1.5:3001', { HOST: '192.168.1.5' })).toBe(true);
    expect(hostAllowed('evil.example:3001', { HOST: '0.0.0.0' })).toBe(false);
  });

  it('honours GTOPT_GUI_ALLOWED_HOSTS (host or host:port)', () => {
    const env = { GTOPT_GUI_ALLOWED_HOSTS: 'gui.example, other.example:8443' };
    expect(hostAllowed('gui.example:3001', env)).toBe(true);
    expect(hostAllowed('other.example:8443', env)).toBe(true);
    expect(hostAllowed('other.example:9999', env)).toBe(false);
    expect(hostAllowed('evil.example', env)).toBe(false);
  });

  it('splits IPv6 and port forms', () => {
    expect(splitHost('[::1]:3001')).toEqual(['[::1]', '3001']);
    expect(splitHost('Host.Example:80')).toEqual(['host.example', '80']);
  });
});
