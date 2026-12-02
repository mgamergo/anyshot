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

/** Finds an executable pkexec in an absolute PATH entry. */
export function findPkexec(): string | undefined {
  const directories = (process.env.PATH ?? '').split(delimiter).filter(isAbsolute);
  for (const dir of directories) {
    const path = join(dir, 'pkexec');
    try {
      if (!statSync(path, { throwIfNoEntry: false })?.isFile()) continue;
      accessSync(path, constants.X_OK);
      return path;
    } catch {}
  }
}
