import { accessSync, constants, readFileSync, statSync } from 'node:fs';
import { delimiter, isAbsolute, join } from 'node:path';

/** The marker electron-builder writes into Debian and RPM packages. */
export function readPackageType(): string | undefined {
  if (process.platform !== 'linux') return;
  try {
    return readFileSync(join(process.resourcesPath, 'package-type'), 'utf8').trim();
  } catch {
    return undefined;
  }
}

/** Match electron-updater's graphical helpers and its use of absolute PATH entries. */
export function hasGraphicalSudo(): boolean {
  const directories = (process.env.PATH ?? '').split(delimiter).filter(isAbsolute);
  return ['gksudo', 'kdesudo', 'pkexec', 'beesu'].some((helper) =>
    directories.some((dir) => {
      const path = join(dir, helper);
      try {
        if (!statSync(path, { throwIfNoEntry: false })?.isFile()) return false;
        accessSync(path, constants.X_OK);
        return true;
      } catch {
        return false;
      }
    }),
  );
}
