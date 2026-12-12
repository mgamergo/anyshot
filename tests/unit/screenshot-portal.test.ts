import { link, mkdtemp, readFile, rm, symlink, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
import { type Message, messageType, Variant } from 'dbus-native';
import { afterEach, describe, expect, it, onTestFinished, vi } from 'vitest';
import { readPortalFile, requestScreenshot, splitDesktop } from '../../src/main/capture/portal';

import { startTestPortal } from './desktop-portal-fixture';

const { show, destroy } = vi.hoisted(() => ({ show: vi.fn(), destroy: vi.fn() }));
vi.mock('node:fs/promises', async (importOriginal) => {
  const fs = await importOriginal<typeof import('node:fs/promises')>();
  return { ...fs, readFile: vi.fn(fs.readFile) };
});
vi.mock('../../src/main/linux-session', () => ({ isGnome: true }));
vi.mock('electron', async () => {
  const { EventEmitter } = await import('node:events');
  return {
    app: { commandLine: { getSwitchValue: () => 'x11' } },
    BrowserWindow: class extends EventEmitter {
      static getFocusedWindow = () => null;
      getNativeWindowHandle = () => Buffer.from([42, 0, 0, 0]);
      destroy = destroy;
      show() {
        show();
        this.emit('focus');
      }
    },
  };
});

describe('portal desktop layout', () => {
  it('uses a shared origin and rounded pixel boundaries in target order', () => {
    const left = { bounds: { x: -2, y: 0, width: 2, height: 2 } };
    const right = { bounds: { x: 0, y: -2, width: 2, height: 4 } };
    // A 4 x 4 logical desktop captured at 150%.
    const pixels = Uint8Array.from({ length: 6 * 6 * 4 }, (_, i) => Math.floor(i / 4));
    const frames = splitDesktop(
      { width: 6, height: 6, rgba: pixels },
      [left, right],
      [right, left],
    );
    expect(frames.map(({ width, height }) => [width, height])).toEqual([
      [3, 6],
      [3, 3],
    ]);
    expect(frames.map(({ rgba }) => [rgba[0], rgba.at(-1)])).toEqual([
      [3, 35],
      [18, 32],
    ]);
    const [single] = splitDesktop({ width: 6, height: 6, rgba: pixels }, [left, right], [right]);
    expect(single).toEqual(frames[0]);
  });
});

describe.skipIf(process.platform !== 'linux')('screenshot portal', () => {
  afterEach(() => {
    vi.unstubAllEnvs();
    vi.mocked(readFile).mockReset();
  });

  it('rejects a missing session bus without an unhandled socket error', async () => {
    const dir = await mkdtemp(join(tmpdir(), 'anyshot-dbus-'));
    try {
      vi.stubEnv('DBUS_SESSION_BUS_ADDRESS', `unix:path=${dir}/missing`);
      await expect(requestScreenshot(AbortSignal.timeout(1000))).rejects.toThrow();
    } finally {
      await rm(dir, { recursive: true });
    }
  });

  it('consumes only a newly created PNG without touching older files or links', async () => {
    const dir = await mkdtemp(join(tmpdir(), 'anyshot-portal-'));
    const path = join(dir, 'Screenshot.png');
    const png = await readFile('resources/icon-256.png');
    const started = Date.now() - 1000;
    try {
      await writeFile(path, png);
      await expect(readPortalFile(path, Date.now() + 1000)).resolves.toEqual(png);
      const alias = join(dir, 'alias');
      await symlink(path, alias);
      await expect(readPortalFile(alias, started)).rejects.toMatchObject({ code: 'ELOOP' });
      const other = join(dir, 'other');
      await link(path, other);
      await expect(readPortalFile(path, started)).resolves.toEqual(png);
      await rm(other);
      await expect(readPortalFile(path, started)).resolves.toEqual(png);
      await expect(readFile(path)).rejects.toMatchObject({ code: 'ENOENT' });
      await writeFile(path, 'not a screenshot');
      await readPortalFile(path, started);
      await expect(readFile(path, 'utf8')).resolves.toBe('not a screenshot');
    } finally {
      await rm(dir, { recursive: true, force: true });
    }
  });

  async function portalFixture() {
    const { desktop, root } = await startTestPortal();
    const file = join(tmpdir(), 'Screenshot (1).png');
    const reply = { status: 0 as number | undefined, path: file };
    const closed = vi.fn();
    const calls: unknown[] = [];
    desktop.setMethodCallHandler(root, 'org.freedesktop.portal.Screenshot', 'Screenshot', [
      (
        parent: string,
        options: { handle_token: string; interactive: boolean },
        request: Message,
      ) => {
        calls.push([parent, options.interactive]);
        const path = `${root}/request/test/${options.handle_token}`;
        const uri = new Variant('s', pathToFileURL(reply.path).href);
        desktop.setMethodCallHandler(path, 'org.freedesktop.portal.Request', 'Close', [closed, '']);
        const respond = (handle: string, code: number) =>
          desktop.connection.message({
            type: messageType.signal,
            serial: desktop.serial++,
            destination: request.sender,
            path: handle,
            interface: 'org.freedesktop.portal.Request',
            member: 'Response',
            signature: 'ua{sv}',
            body: [code, { uri }],
          });
        respond(`${path}_other`, 2);
        if (reply.status !== undefined) respond(path, reply.status);
        return path;
      },
      'o',
    ]);
    return { calls, file, closed, reply, desktop, root };
  }

  it.each(['registered', 'inferred'])(
    'parents only the first GNOME prompt with %s desktop identity',
    async (identity) => {
      show.mockClear();
      destroy.mockClear();
      const { calls, reply, desktop, root, file } = await portalFixture();
      const dir = await mkdtemp(join(tmpdir(), 'anyshot-grant-'));
      onTestFinished(() => rm(dir, { recursive: true, force: true }));
      const first = join(dir, 'dialog.png');
      await writeFile(first, await readFile('resources/icon-256.png'));
      const register = vi.fn();
      if (identity === 'registered')
        desktop.setMethodCallHandler(root, 'org.freedesktop.host.portal.Registry', 'Register', [
          register,
          '',
        ]);
      const store = 'org.freedesktop.impl.portal.PermissionStore';
      await desktop.requestName(store, 0);
      desktop.setMethodCallHandler(
        '/org/freedesktop/impl/portal/PermissionStore',
        store,
        'Lookup',
        [
          () => {
            const granted = calls.length > 0;
            reply.path = granted ? file : first;
            return [granted ? { anyshot: ['yes'] } : { '': ['yes'] }, new Variant('y', 0)];
          },
          'a{sas}v',
        ],
      );
      if (identity === 'inferred')
        vi.mocked(readFile).mockResolvedValueOnce('0::/app.slice/app-gnome-anyshot-129.scope\n');
      await expect(requestScreenshot(AbortSignal.timeout(2000))).resolves.toBe(file);
      if (identity === 'registered') expect(register.mock.calls[0]?.[0]).toBe('anyshot');
      expect(calls).toEqual([
        ['x11:2a', false],
        ['', false],
      ]);
      if (identity === 'inferred')
        vi.mocked(readFile).mockResolvedValueOnce('0::/app.slice/app-gnome-anyshot-129.scope\n');
      await expect(requestScreenshot(AbortSignal.timeout(1500))).resolves.toBe(file);
      expect(calls).toHaveLength(3);
      expect(show).toHaveBeenCalledOnce();
      expect(destroy).toHaveBeenCalledOnce();
    },
  );

  it('matches even a fast unicast response, respects cancellation, and closes a stalled request', async () => {
    const { calls, closed, reply, file } = await portalFixture();
    vi.mocked(readFile).mockResolvedValue('0::/user.slice/user-1000.slice/session-4.scope\n');
    await expect(requestScreenshot(AbortSignal.timeout(1500))).resolves.toBe(file);
    expect(calls).toEqual([['', false]]);
    reply.status = 1;
    await expect(requestScreenshot(AbortSignal.timeout(1500))).rejects.toMatchObject({
      name: 'AbortError',
    });
    reply.status = 2;
    await expect(requestScreenshot(AbortSignal.timeout(1500))).rejects.toThrow('denied access');
    reply.status = undefined;
    const cancel = new AbortController();
    const waiting = requestScreenshot(cancel.signal);
    await vi.waitFor(() => expect(calls).toHaveLength(4));
    cancel.abort();
    await expect(waiting).rejects.toMatchObject({ name: 'AbortError' });
    await vi.waitFor(() => expect(closed).toHaveBeenCalledOnce());
  });
});
