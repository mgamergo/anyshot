import { describe, expect, it } from 'vitest';
import { ppmToRgba, waylandOutputName } from '../../src/main/capture/match';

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
