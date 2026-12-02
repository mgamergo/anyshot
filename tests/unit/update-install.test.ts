import { createHash } from 'node:crypto';
import { EventEmitter } from 'node:events';
import { readFileSync, statSync } from 'node:fs';
import { mkdtemp, readdir, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { basename, dirname, join } from 'node:path';
import { PassThrough } from 'node:stream';
import { afterEach, beforeEach, expect, vi, it as vitestIt } from 'vitest';

// The Debian package installer only runs on Linux; Windows lacks POSIX modes and pkexec.
const it = vitestIt.skipIf(process.platform === 'win32');

import type { UpdateOffer, UpdateStatus } from '../../src/shared/update';

const mocks = vi.hoisted(() => ({
  handle: vi.fn(),
  send: vi.fn(),
  spawn: vi.fn(),
  relaunch: vi.fn(),
  quit: vi.fn(),
  download: vi.fn(),
  clear: vi.fn(),
  findPkexec: vi.fn<() => string | undefined>(),
  readPackageType: vi.fn(() => 'deb'),
  downloaded: { file: null as string | null, downloadedFileInfo: { sha512: '' } },
}));

vi.mock('node:child_process', () => ({ spawn: mocks.spawn }));

vi.mock('electron', async () => {
  const { EventEmitter } = await import('node:events');
  return {
    autoUpdater: new EventEmitter(),
    app: { relaunch: mocks.relaunch, quit: mocks.quit },
  };
});

vi.mock('electron-updater', async () => {
  const { EventEmitter } = await import('node:events');
  class LinuxUpdater extends EventEmitter {
    protected downloadedUpdateHelper = { ...mocks.downloaded, clear: mocks.clear };

    // Match the inherited shell escaping in electron-updater's LinuxUpdater.
    protected get installerPath(): string | null {
      return (
        this.downloadedUpdateHelper.file
          ?.replace(/\\/g, '\\\\')
          .replace(/([\x60$!" ;|&()<>])/g, '\\$1')
          .replace(/[\n\r]/g, '') ?? null
      );
    }

    downloadUpdate = mocks.download;
  }
  class DebUpdater extends LinuxUpdater {}
  return { default: { DebUpdater, autoUpdater: new DebUpdater() } };
});

vi.mock('../../src/main/ipc', () => ({ handle: mocks.handle }));
vi.mock('../../src/main/paths', () => ({}));
vi.mock('../../src/main/settings-store', () => ({}));
vi.mock('../../src/main/update-platform', () => ({
  readPackageType: mocks.readPackageType,
  findPkexec: mocks.findPkexec,
}));
vi.mock('../../src/main/windows', () => ({
  createWindow: () => ({ once: vi.fn() }),
  send: mocks.send,
}));

const offer: UpdateOffer = {
  version: '0.3.3',
  current: '0.3.2',
  notes: [],
  releaseUrl: 'https://github.com/mgamergo/anyshot/releases/tag/v0.3.3',
  canInstall: true,
};
const packageBytes = Buffer.from('verified Debian test package');
let fixture: string;
let installer: string;

class Child extends EventEmitter {
  stderr = new PassThrough();
}

function complete(child: Child, code: number | null, signal?: string): void {
  child.stderr.end();
  child.emit('close', code, signal);
}

async function installHandler(): Promise<() => Promise<void>> {
  const update = await import('../../src/main/update');
  update.useUpdater(await update.electronUpdater());
  update.showUpdate(offer);
  const install = mocks.handle.mock.calls.find(([channel]) => channel === 'update:install')?.[1];
  if (!install) throw new Error('Expected update install handler');
  return install;
}

function expectStatus(status: UpdateStatus): void {
  expect(mocks.send).toHaveBeenLastCalledWith(expect.anything(), 'update:status', status);
}

beforeEach(async () => {
  vi.resetModules();
  vi.clearAllMocks();
  fixture = await mkdtemp(join(tmpdir(), 'anyshot updater test-'));
  installer = join(fixture, "anyshot's update [3]; test.deb");
  await writeFile(installer, packageBytes, { mode: 0o644 });
  vi.stubEnv('TMPDIR', fixture);
  mocks.downloaded.file = installer;
  mocks.downloaded.downloadedFileInfo = {
    sha512: createHash('sha512').update(packageBytes).digest('base64'),
  };
  mocks.download.mockReset().mockResolvedValue([]);
  mocks.clear.mockReset().mockResolvedValue(undefined);
  mocks.spawn.mockReset().mockImplementation(() => {
    const child = new Child();
    queueMicrotask(() => complete(child, 0));
    return child;
  });
  mocks.findPkexec.mockReset().mockReturnValue('/usr/bin/pkexec');
  mocks.readPackageType.mockReturnValue('deb');
});

afterEach(async () => {
  vi.restoreAllMocks();
  vi.unstubAllEnvs();
  vi.useRealTimers();
  await rm(fixture, { recursive: true, force: true });
});

const repair =
  'The package state may need repair. Run sudo dpkg --configure -a or sudo apt-get -f install before retrying.';

const failures: [
  { code: number | null; stderr?: string; signal?: string; error?: Error },
  string,
][] = [
  [{ code: 126 }, 'Update cancelled, nothing changed'],
  [{ code: 127 }, 'Update cancelled, nothing changed'],
  [{ code: 2, stderr: 'dpkg: dependency problems\n' }, `dpkg failed (exit code 2). ${repair}`],
  [{ code: null, signal: 'SIGTERM' }, `dpkg failed (signal SIGTERM). ${repair}`],
  [{ code: null, error: new Error('spawn pkexec ENOENT') }, 'spawn pkexec ENOENT'],
];

it.each(failures)(
  'reports %s and retries with a fresh verified package before restarting',
  async (failure, message) => {
    const install = await installHandler();
    const paths: string[] = [];
    mocks.spawn.mockImplementation((_pkexec, args: string[]) => {
      const child = new Child();
      const path = args[2];
      if (!path) throw new Error('Expected an installer path');
      paths.push(path);
      // Reading in spawn proves the raw cache path worked even with spaces and shell punctuation.
      expect(readFileSync(path)).toEqual(packageBytes);
      expect(statSync(path).mode & 0o777).toBe(0o600);
      expect(statSync(dirname(path)).mode & 0o777).toBe(0o700);
      queueMicrotask(() => {
        if (paths.length === 1) {
          if (failure.stderr) child.stderr.write(failure.stderr);
          if (failure.error) child.emit('error', failure.error);
          complete(child, failure.code, failure.signal);
        } else complete(child, 0);
      });
      return child;
    });
    const warn = vi.spyOn(console, 'warn').mockImplementation(() => {});
    const { autoUpdater } = await import('electron');
    const quitForUpdate = vi.fn();
    autoUpdater.once('before-quit-for-update', quitForUpdate);

    await install();

    expect(mocks.spawn).toHaveBeenCalledExactlyOnceWith(
      '/usr/bin/pkexec',
      ['/usr/bin/dpkg', '-i', paths[0]],
      { shell: false, signal: expect.any(AbortSignal), stdio: ['ignore', 'ignore', 'pipe'] },
    );
    expect(paths[0]).not.toBe(installer);
    expectStatus({ state: 'error', message });
    if (failure.stderr) expect(warn).toHaveBeenCalledWith('[update] dpkg:', failure.stderr.trim());
    expect(mocks.relaunch).not.toHaveBeenCalled();
    expect(mocks.quit).not.toHaveBeenCalled();

    await install();

    expect(mocks.spawn).toHaveBeenCalledTimes(2);
    expect(paths[0]).not.toBe(paths[1]);
    expect(await readdir(fixture)).toEqual([basename(installer)]);
    expect(mocks.relaunch).toHaveBeenCalledOnce();
    expect(quitForUpdate).toHaveBeenCalledOnce();
    expect(mocks.quit).toHaveBeenCalledOnce();
    expect(mocks.relaunch).toHaveBeenCalledBefore(mocks.quit);
  },
);

it('rejects a changed cached installer before authorization on retry', async () => {
  const install = await installHandler();
  mocks.spawn.mockImplementationOnce(() => {
    const child = new Child();
    queueMicrotask(() => complete(child, 126));
    return child;
  });
  await install();

  await writeFile(installer, 'different package bytes');
  await install();

  expect(mocks.spawn).toHaveBeenCalledOnce();
  expect(mocks.clear).toHaveBeenCalledOnce();
  expect(mocks.quit).not.toHaveBeenCalled();
  expect(await readdir(fixture)).toEqual([basename(installer)]);
  expectStatus({
    state: 'error',
    message: 'The downloaded installer failed verification. Try downloading it again.',
  });
});

it('reports an active recording before downloading or authorizing an install', async () => {
  const install = await installHandler();
  const { setAppState } = await import('../../src/main/app-state');
  setAppState({ recording: true });

  await install();

  expectStatus({ state: 'error', message: 'Stop your recording before installing the update.' });
  expect(mocks.download).not.toHaveBeenCalled();
  expect(mocks.spawn).not.toHaveBeenCalled();
});

it('checks for a recording again after the download', async () => {
  const install = await installHandler();
  const { setAppState } = await import('../../src/main/app-state');
  mocks.download.mockImplementationOnce(async () => setAppState({ recording: true }));

  await install();

  expectStatus({ state: 'error', message: 'Stop your recording before installing the update.' });
  expect(mocks.spawn).not.toHaveBeenCalled();
});

it('restarts only after a recording that began during authorization finishes', async () => {
  const install = await installHandler();
  const { setAppState } = await import('../../src/main/app-state');
  const child = new Child();
  mocks.spawn.mockReturnValueOnce(child);
  const request = install();
  await vi.waitFor(() => expect(mocks.spawn).toHaveBeenCalledOnce());
  setAppState({ recording: true });
  complete(child, 0);

  await vi.waitFor(async () => expect(await readdir(fixture)).toHaveLength(1));
  expect(mocks.quit).not.toHaveBeenCalled();
  setAppState({ recording: false });
  await request;
  expect(mocks.quit).toHaveBeenCalledOnce();
});

it('times out without letting a retry race a privileged installer that is still running', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] });
  const { DEB_INSTALL_TIMEOUT_MS, electronUpdater } = await import('../../src/main/update');
  const updater = await electronUpdater();
  const child = new Child();
  mocks.spawn.mockReturnValueOnce(child);
  const request = expect(updater.install()).rejects.toThrow('The update installer timed out');

  await vi.waitFor(() => expect(mocks.spawn).toHaveBeenCalledOnce());
  await vi.advanceTimersByTimeAsync(DEB_INSTALL_TIMEOUT_MS);
  await request;

  const [, argv, options] = mocks.spawn.mock.calls[0] ?? [];
  expect(options.signal.aborted).toBe(true);
  child.emit('error', new Error('kill EPERM'));
  await expect(updater.install()).rejects.toThrow(
    'The previous update installer is still running.',
  );
  expect(readFileSync(argv[2])).toEqual(packageBytes);
  expect(mocks.quit).not.toHaveBeenCalled();

  complete(child, 0);
  await vi.waitFor(async () => expect(await readdir(fixture)).toHaveLength(1));
  await expect(updater.install()).resolves.toBeUndefined();
  expect(mocks.quit).toHaveBeenCalledOnce();
});

it.each([
  [
    'missing installer',
    'The downloaded installer is missing.',
    () => {
      mocks.downloaded.file = null;
    },
  ],
  [
    'missing checksum',
    'The downloaded installer has no SHA-512 checksum.',
    () => {
      mocks.downloaded.downloadedFileInfo.sha512 = '';
    },
  ],
  [
    'missing pkexec',
    'pkexec is required to authorize the update.',
    () => {
      mocks.findPkexec.mockReturnValue(undefined);
    },
  ],
  [
    'RPM package',
    'RPM packages require a manual update.',
    () => {
      mocks.readPackageType.mockReturnValue('rpm');
    },
  ],
])('refuses to launch the installer for %s', async (_scenario, message, setup) => {
  setup();
  const { electronUpdater } = await import('../../src/main/update');
  const updater = await electronUpdater();
  await expect(updater.install()).rejects.toThrow(message);
  expect(mocks.spawn).not.toHaveBeenCalled();
  expect(mocks.quit).not.toHaveBeenCalled();
});
