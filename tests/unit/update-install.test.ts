import { beforeEach, expect, it, vi } from 'vitest';
import type { UpdateOffer, UpdateStatus } from '../../src/shared/update';

const mocks = vi.hoisted(() => ({
  handle: vi.fn(),
  send: vi.fn(),
  spawnSync: vi.fn(),
  relaunch: vi.fn(),
  quit: vi.fn(),
  findPkexec: vi.fn<() => string | undefined>(),
  readPackageType: vi.fn(() => 'deb'),
}));

const installer = "/tmp/anyshot's update [3]; test.deb";

vi.mock('node:child_process', () => ({ spawnSync: mocks.spawnSync }));

vi.mock('electron', async () => {
  const { EventEmitter } = await import('node:events');
  return { autoUpdater: new EventEmitter() };
});

vi.mock('electron-updater', async () => {
  const { EventEmitter } = await import('node:events');
  const { autoUpdater } = await import('electron');
  class DebUpdater extends EventEmitter {
    protected installerPath = installer;
    protected app = { relaunch: mocks.relaunch };

    protected doInstall(_options: { isForceRunAfter: boolean }): boolean {
      return false;
    }

    async downloadUpdate(): Promise<void> {}

    quitAndInstall(_silent: boolean, isForceRunAfter: boolean): void {
      try {
        if (!this.doInstall({ isForceRunAfter })) return;
      } catch (error) {
        this.emit('error', error);
        return;
      }
      setImmediate(() => {
        autoUpdater.emit('before-quit-for-update');
        mocks.quit();
      });
    }
  }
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

beforeEach(() => {
  vi.resetModules();
  vi.clearAllMocks();
  mocks.spawnSync.mockReset().mockReturnValue({ status: 0, stderr: '' });
  mocks.findPkexec.mockReset().mockReturnValue('/usr/bin/pkexec');
  mocks.readPackageType.mockReturnValue('deb');
});

it.each([
  [{ status: 126 }, 'Update authorization was cancelled.'],
  [{ status: 127 }, 'Could not authorize the update.'],
  [{ status: 2 }, 'dpkg failed (exit code 2).'],
  [{ status: 1, stderr: 'dpkg: dependency problems\n' }, 'dpkg: dependency problems'],
  [{ status: null, signal: 'SIGTERM' }, 'dpkg failed (signal SIGTERM).'],
  [{ error: new Error('spawn pkexec ENOENT') }, 'spawn pkexec ENOENT'],
])('reports %s and allows retry without quitting', async (failure, message) => {
  const update = await import('../../src/main/update');
  update.useUpdater(await update.electronUpdater());
  update.showUpdate(offer);
  const install = mocks.handle.mock.calls.find(([channel]) => channel === 'update:install')?.[1];
  mocks.spawnSync.mockReturnValueOnce({ stderr: '', ...failure });

  await install();

  expect(mocks.spawnSync).toHaveBeenCalledExactlyOnceWith(
    '/usr/bin/pkexec',
    ['/usr/bin/dpkg', '-i', installer],
    { encoding: 'utf8', shell: false },
  );
  expect(mocks.send).toHaveBeenLastCalledWith(expect.anything(), 'update:status', {
    state: 'error',
    message,
  } satisfies UpdateStatus);
  expect(mocks.relaunch).not.toHaveBeenCalled();
  expect(mocks.quit).not.toHaveBeenCalled();

  await install();

  expect(mocks.spawnSync).toHaveBeenCalledTimes(2);
  expect(mocks.relaunch).toHaveBeenCalledTimes(1);
  expect(mocks.quit).toHaveBeenCalledTimes(1);
});

it('reports a missing pkexec without running an installer', async () => {
  mocks.findPkexec.mockReturnValue(undefined);
  const { electronUpdater } = await import('../../src/main/update');
  const updater = await electronUpdater();
  await expect(updater.install()).rejects.toThrow('pkexec is required to authorize the update.');
  expect(mocks.spawnSync).not.toHaveBeenCalled();
  expect(mocks.quit).not.toHaveBeenCalled();
});

it('blocks RPM installation even if an install is requested directly', async () => {
  mocks.readPackageType.mockReturnValue('rpm');
  const { electronUpdater } = await import('../../src/main/update');
  const updater = await electronUpdater();
  await expect(updater.install()).rejects.toThrow('RPM packages require a manual update.');
  expect(mocks.spawnSync).not.toHaveBeenCalled();
  expect(mocks.quit).not.toHaveBeenCalled();
});
