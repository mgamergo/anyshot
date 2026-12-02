import { beforeEach, expect, it, vi } from 'vitest';
import type { UpdateOffer, UpdateStatus } from '../../src/shared/update';

const mocks = vi.hoisted(() => ({
  handle: vi.fn(),
  send: vi.fn(),
  runCommand: vi.fn(),
  relaunch: vi.fn(),
  quit: vi.fn(),
  hasGraphicalSudo: vi.fn(() => true),
}));

vi.mock('electron', async () => {
  const { EventEmitter } = await import('node:events');
  return { autoUpdater: new EventEmitter() };
});

vi.mock('electron-updater', async () => {
  const { EventEmitter } = await import('node:events');
  const { autoUpdater } = await import('electron');
  class DebUpdater extends EventEmitter {
    protected installerPath = '/tmp/anyshot.deb';
    protected downloadedUpdateHelper = { file: this.installerPath };
    protected runCommandWithSudoIfNeeded = mocks.runCommand;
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
  return { default: { DebUpdater } };
});

vi.mock('../../src/main/ipc', () => ({ handle: mocks.handle }));
vi.mock('../../src/main/paths', () => ({}));
vi.mock('../../src/main/settings-store', () => ({}));
vi.mock('../../src/main/update-platform', () => ({
  readPackageType: () => 'deb',
  hasGraphicalSudo: mocks.hasGraphicalSudo,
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
});

it.each([
  ['Command pkexec exited with code 126', 'Update authorization was cancelled.'],
  ['Command pkexec exited with code 127', 'Could not authorize the update.'],
  ['Command pkexec exited with code 2', 'Command pkexec exited with code 2'],
])('reports %s and allows retry without quitting', async (failure, message) => {
  const update = await import('../../src/main/update');
  update.useUpdater(await update.electronUpdater());
  update.showUpdate(offer);
  const install = mocks.handle.mock.calls.find(([channel]) => channel === 'update:install')?.[1];
  mocks.runCommand.mockImplementationOnce(() => {
    throw new Error(failure);
  });

  await install();

  expect(mocks.runCommand.mock.calls).toEqual([[['dpkg', '-i', '/tmp/anyshot.deb']]]);
  expect(mocks.send).toHaveBeenLastCalledWith(expect.anything(), 'update:status', {
    state: 'error',
    message,
  } satisfies UpdateStatus);
  expect(mocks.relaunch).not.toHaveBeenCalled();
  expect(mocks.quit).not.toHaveBeenCalled();

  await install();

  expect(mocks.runCommand).toHaveBeenCalledTimes(2);
  expect(mocks.relaunch).toHaveBeenCalledTimes(1);
  expect(mocks.quit).toHaveBeenCalledTimes(1);
});
