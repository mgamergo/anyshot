import { randomUUID } from 'node:crypto';
import { on } from 'node:events';
import { readFile } from 'node:fs/promises';
import {
  DBusError,
  type Message,
  type MessageBus,
  messageType,
  sessionBus,
  Variant,
} from 'dbus-native';

export const DESKTOP = 'org.freedesktop.portal.Desktop';
export const PORTAL_PATH = '/org/freedesktop/portal/desktop';
const REQUEST = 'org.freedesktop.portal.Request';
const PORTAL_UNAVAILABLE = new Set([
  'org.freedesktop.DBus.Error.ServiceUnknown',
  'org.freedesktop.DBus.Error.UnknownInterface',
  'org.freedesktop.DBus.Error.UnknownMethod',
]);

export function unavailable(error: unknown): boolean {
  return error instanceof DBusError && !!error.dbusName && PORTAL_UNAVAILABLE.has(error.dbusName);
}

export function connectPortal(): MessageBus {
  const bus = sessionBus({ timeout: 5000 });
  // Socket errors can arrive while registering, before the Response listener exists.
  // The bus rejects outstanding calls on disconnect.
  bus.connection.on('error', () => {});
  return bus;
}

export async function registerDesktop(bus: MessageBus, signal: AbortSignal): Promise<string> {
  try {
    await bus.invoke<void>(
      {
        destination: DESKTOP,
        path: PORTAL_PATH,
        interface: 'org.freedesktop.host.portal.Registry',
        member: 'Register',
        signature: 'sa{sv}',
        body: ['anyshot', {}],
      },
      { signal },
    );
    return 'anyshot';
  } catch (error) {
    if (unavailable(error)) {
      // Portals before Registry infer the app from its systemd user unit. Never
      // suppress Anyshot's own consent prompt based on an anonymous grant.
      const groups = await readFile('/proc/self/cgroup', 'utf8').catch(() => undefined);
      const appUnit = /\/app-[^/\n]+\.(?:scope|service|slice)(?:\/|$)/m;
      return groups && !appUnit.test(groups) ? '' : 'anyshot';
    }
    // An AppImage without an installed desktop entry uses the host identity.
    if (error instanceof DBusError && error.dbusName === 'org.freedesktop.portal.Error.Failed') {
      return '';
    }
    throw error;
  }
}

export async function portalRequest(
  bus: MessageBus,
  signal: AbortSignal,
  request: {
    interface: string;
    member: string;
    signature: string;
    args?: unknown[];
    options?: Record<string, Variant>;
  },
): Promise<Record<string, unknown>> {
  signal.throwIfAborted();
  // A fast portal can send the unicast Response in the same read as the method reply.
  const messages = on(bus.connection, 'message', { signal, close: ['close'] });
  let handle: string | undefined;
  try {
    const token = `anyshot_${randomUUID().replaceAll('-', '')}`;
    const path = await bus.invoke<unknown>(
      {
        destination: DESKTOP,
        path: PORTAL_PATH,
        interface: request.interface,
        member: request.member,
        signature: request.signature,
        body: [
          ...(request.args ?? []),
          { handle_token: new Variant('s', token), ...request.options },
        ],
      },
      { signal },
    );
    if (typeof path !== 'string' || !path.startsWith(`${PORTAL_PATH}/request/`)) {
      throw new Error('Invalid desktop portal request handle');
    }
    handle = path;
    // The call may have activated the service. Only accept that owner's signal.
    const owner = await bus.getNameOwner(DESKTOP);
    for await (const [raw] of messages) {
      const message: Message = raw;
      if (
        message.type !== messageType.signal ||
        message.sender !== owner ||
        message.path !== handle ||
        message.interface !== REQUEST ||
        message.member !== 'Response'
      )
        continue;
      const [code, results] = message.body ?? [];
      if (code === 1) throw new DOMException(`${request.member} cancelled`, 'AbortError');
      if (code !== 0 || !results || typeof results !== 'object') {
        throw new Error(`${request.member} portal denied access or failed`);
      }
      return results as Record<string, unknown>;
    }
    throw new Error('Desktop portal disconnected');
  } finally {
    if (signal.aborted && handle) {
      // close() flushes pending writes before disconnecting.
      void bus
        .invoke({ destination: DESKTOP, path: handle, interface: REQUEST, member: 'Close' })
        .catch(() => {});
    }
    await messages.return?.();
  }
}
