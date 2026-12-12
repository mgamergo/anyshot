import { globalShortcut, Notification } from 'electron';
import type { HotkeyFailure, HotkeyReport } from '../shared/ipc';
import {
  HOTKEY_ACTIONS,
  HOTKEY_LABELS,
  type HotkeyAction,
  type Settings,
} from '../shared/settings';
import { isGnome, isWayland } from './linux-session';

export type { HotkeyFailure, HotkeyReport } from '../shared/ipc';

interface ShortcutSet {
  hotkeys: Settings['hotkeys'];
  actions: HotkeyAction[];
}

let shortcutSession: { controller: AbortController; saved?: ShortcutSet } | undefined;
let latestReport: HotkeyReport = { registered: [], unconfirmed: [], failed: [] };

const MODIFIER_ALIASES: Record<string, string> = {
  ctrl: 'commandorcontrol',
  control: 'commandorcontrol',
  cmdorctrl: 'commandorcontrol',
  commandorcontrol: 'commandorcontrol',
  cmd: 'super',
  command: 'super',
  meta: 'super',
  super: 'super',
  option: 'alt',
  alt: 'alt',
  shift: 'shift',
};

function canonicalAccelerator(accelerator: string): string {
  const tokens = accelerator
    .split('+')
    .map((part) => part.trim().toLowerCase())
    .filter(Boolean);
  const key = tokens.pop() ?? '';
  const mods = [...new Set(tokens.map((t) => MODIFIER_ALIASES[t] ?? t))].sort();
  return [...mods, key].join('+');
}

export function getHotkeyReport(): HotkeyReport {
  return latestReport;
}

/** Re-registers all global shortcuts from settings. Event-driven: no polling. */
export function registerHotkeys(
  hotkeys: Settings['hotkeys'],
  run: (action: HotkeyAction) => void,
  options?: { portal?: boolean; xwayland?: (report: HotkeyReport) => void },
): HotkeyReport {
  const saved = shortcutSession?.saved;
  unregisterHotkeys();
  const registered = new Map<string, HotkeyAction>();
  const portal = options?.portal ?? isWayland;
  const report: HotkeyReport = { registered: [], unconfirmed: [], failed: [] };
  for (const action of HOTKEY_ACTIONS) {
    const accelerator = hotkeys[action];
    if (!accelerator) continue;
    const canonical = canonicalAccelerator(accelerator);
    const conflictWith = registered.get(canonical);
    if (conflictWith) {
      report.failed.push({ action, accelerator, conflictWith });
      continue;
    }
    let ok = false;
    try {
      ok = !!options?.xwayland || globalShortcut.register(accelerator, () => run(action));
    } catch {
      ok = false;
    }
    if (ok) {
      registered.set(canonical, action);
      if (portal || options?.xwayland) report.unconfirmed.push(action);
      else report.registered.push(action);
    } else {
      report.failed.push({ action, accelerator });
    }
  }
  latestReport = report;
  if (options?.xwayland && report.unconfirmed.length > 0) {
    const publish = options.xwayland;
    const session = { controller: new AbortController(), saved };
    shortcutSession = session;
    const { signal } = session.controller;
    const update = (bound: HotkeyAction[] | undefined) => {
      if (signal.aborted) return;
      if (!bound) {
        // No GlobalShortcuts service. X11 keys still work in XWayland apps.
        publish(registerHotkeys(hotkeys, run, { portal: true }));
        return;
      }
      const failed = report.unconfirmed
        .filter((action) => !bound.includes(action))
        .map((action) => ({ action, accelerator: hotkeys[action] }));
      latestReport = { registered: bound, failed: [...report.failed, ...failed], unconfirmed: [] };
      publish(latestReport);
    };
    void import('./wayland-shortcuts')
      .then(async ({ listenForShortcuts }) => {
        const requested = { hotkeys, actions: report.unconfirmed };
        try {
          await listenForShortcuts(
            hotkeys,
            requested.actions,
            run,
            (bound) => {
              if (bound) session.saved = requested;
              update(bound);
            },
            signal,
          );
        } catch (error) {
          // GNOME rejects the whole edit on cancel and replaces its saved list
          // on every successful bind. Restore the entire prior set (even disabled
          // entries), but only dispatch and report unchanged actions.
          if (signal.aborted || !isGnome || !saved || latestReport !== report) throw error;
          const unchanged = (key: HotkeyAction) =>
            requested.actions.includes(key) && saved.hotkeys[key] === hotkeys[key];
          if (!saved.actions.some(unchanged) || requested.actions.every(unchanged)) throw error;
          await listenForShortcuts(
            saved.hotkeys,
            saved.actions,
            (key) => {
              if (unchanged(key)) run(key);
            },
            (bound) => update(bound?.filter(unchanged)),
            signal,
          );
        }
      })
      .catch((error) => {
        if (signal.aborted) return;
        if (!(error instanceof Error && error.name === 'AbortError'))
          console.warn('[hotkeys] portal registration failed', error);
        update([]);
      });
  }
  if (report.failed.length > 0) {
    console.warn('[hotkeys] could not register', report.failed);
  }
  return report;
}

export function unregisterHotkeys(): void {
  shortcutSession?.controller.abort();
  shortcutSession = undefined;
  globalShortcut.unregisterAll();
  latestReport = { registered: [], unconfirmed: [], failed: [] };
}

export function formatHotkeyFailureNotification(
  failed: HotkeyFailure[],
): { title: string; body: string } | null {
  const first = failed[0];
  if (!first) return null;
  if (failed.length === 1) {
    const label = HOTKEY_LABELS[first.action];
    return {
      title: 'Shortcut unavailable',
      body: first.conflictWith
        ? `${label} (${first.accelerator}) conflicts with ${HOTKEY_LABELS[first.conflictWith]}.`
        : `${label} (${first.accelerator}) could not be registered.`,
    };
  }
  const list = failed.map((f) => `${HOTKEY_LABELS[f.action]} (${f.accelerator})`).join(', ');
  return {
    title: 'Shortcuts unavailable',
    body: `${failed.length} shortcuts could not be registered: ${list}.`,
  };
}

export function notifyHotkeyFailures(failed: HotkeyFailure[]): void {
  const message = formatHotkeyFailureNotification(failed);
  if (message) new Notification(message).show();
}
