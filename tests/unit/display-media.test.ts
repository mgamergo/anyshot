import type { DesktopCapturerSource, WebContents } from 'electron';
import { expect, it, vi } from 'vitest';

type Handler = (request: { frame: object }, reply: (result: object) => void) => Promise<void>;

const { getSources, setHandler, fromFrame } = vi.hoisted(() => ({
  getSources: vi.fn(),
  setHandler: vi.fn<(handler: Handler) => void>(),
  fromFrame: vi.fn(),
}));
vi.mock('electron', () => ({
  desktopCapturer: { getSources },
  session: { defaultSession: { setDisplayMediaRequestHandler: setHandler } },
  webContents: { fromFrame },
}));
vi.mock('../../src/main/windows', () => ({ onSessionReady: (ready: () => void) => ready() }));

it('gives the approved PipeWire source to its recorder once without reopening a picker', async () => {
  const { setCaptureDisplay } = await import('../../src/main/display-media');
  const contents = { isDestroyed: () => false } as WebContents;
  const source = { display_id: '', id: 'screen:1:0:s' } as DesktopCapturerSource;
  const handle = setHandler.mock.calls[0]?.[0];
  if (!handle) throw new Error('Missing media request handler');
  const reply = vi.fn();
  setCaptureDisplay(contents, 2, source);
  fromFrame.mockReturnValueOnce({ isDestroyed: () => false }).mockReturnValue(contents);
  await handle({ frame: {} }, reply);
  await handle({ frame: {} }, reply);
  await handle({ frame: {} }, reply);
  expect(reply.mock.calls).toEqual([[{}], [{ video: source }], [{}]]);
  expect(getSources).not.toHaveBeenCalled();
});
