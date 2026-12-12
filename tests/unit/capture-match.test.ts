import { describe, expect, it } from 'vitest';
import {
  bgraToRgba,
  ppmToRgba,
  sharedDisplay,
  waylandOutputName,
} from '../../src/main/capture/match';

it('restores straight RGBA for translucent desktop edges without darkening them twice', () => {
  const bitmap = new Uint8Array([30, 20, 10, 255, 50, 34, 19, 149, 0, 0, 0, 0]);
  expect([...bgraToRgba(bitmap)]).toEqual([10, 20, 30, 255, 33, 58, 86, 149, 0, 0, 0, 0]);
});

it('identifies a shared screen by ID or a unique aspect ratio, never by guesswork between identical screens', () => {
  const laptop = { id: 33, scaleFactor: 1, bounds: { x: 0, y: 0, width: 1280, height: 800 } };
  const second = { id: 35, scaleFactor: 1, bounds: { x: 1280, y: 0, width: 1024, height: 768 } };
  const displays = [laptop, second];
  const thumbnail = { width: 1067, height: 800 };
  expect(sharedDisplay(displays, '33', thumbnail)).toBe(laptop);
  expect(sharedDisplay(displays, '', thumbnail)).toBe(second);
  expect(sharedDisplay([...displays, { ...second, id: 36 }], '', thumbnail)).toBeUndefined();
});

describe('waylandOutputName', () => {
  it('takes the connector from an Electron Wayland display label', () => {
    expect(waylandOutputName('Sony - SONY TV - HDMI-A-1')).toBe('HDMI-A-1');
    expect(waylandOutputName('BOE - 0x0CF1 - eDP-1')).toBe('eDP-1');
    expect(waylandOutputName('DP-2')).toBe('DP-2');
  });

  it('returns undefined when the label has no connector', () => {
    expect(waylandOutputName('Built-in display')).toBeUndefined();
    expect(waylandOutputName('')).toBeUndefined();
    expect(waylandOutputName(undefined)).toBeUndefined();
  });
});

describe('ppmToRgba', () => {
  const encode = (header: string, rgb: number[]) =>
    new Uint8Array([...new TextEncoder().encode(header), ...rgb]);

  it('decodes a P6 image into opaque RGBA', () => {
    const frame = ppmToRgba(encode('P6\n2 1\n255\n', [1, 2, 3, 4, 5, 6]));
    expect(frame.width).toBe(2);
    expect(frame.height).toBe(1);
    expect([...frame.rgba]).toEqual([1, 2, 3, 255, 4, 5, 6, 255]);
  });

  it('skips header comments', () => {
    const frame = ppmToRgba(encode('P6\n# grim\n1 1\n255\n', [9, 8, 7]));
    expect([...frame.rgba]).toEqual([9, 8, 7, 255]);
  });

  it('rejects other formats and truncated data', () => {
    expect(() => ppmToRgba(encode('P3\n1 1\n255\n', [0, 0, 0]))).toThrow();
    expect(() => ppmToRgba(encode('P6\n2 2\n255\n', [0, 0, 0]))).toThrow();
  });
});
