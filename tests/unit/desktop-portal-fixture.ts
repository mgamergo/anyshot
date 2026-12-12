import { createBroker, sessionBus } from 'dbus-native';
import { onTestFinished, vi } from 'vitest';

export async function startTestPortal() {
  const broker = createBroker();
  const address = await new Promise<string>((resolve, reject) => {
    broker.once('error', reject);
    broker.listen((_error, address) => resolve(address));
  });
  vi.stubEnv('DBUS_SESSION_BUS_ADDRESS', address);
  const desktop = sessionBus();
  const root = '/org/freedesktop/portal/desktop';
  onTestFinished(async () => {
    await desktop.close();
    await new Promise<void>((resolve) => broker.close(resolve));
  });
  await desktop.requestName('org.freedesktop.portal.Desktop', 0);
  return { desktop, root };
}
