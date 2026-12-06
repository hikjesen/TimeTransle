import { afterEach, describe, expect, it, vi } from 'vitest';
import { isValidSpeed, NativeBridge } from './bridge';

afterEach(() => vi.unstubAllGlobals());

describe('v2 WebView bridge', () => {
  it('accepts only numeric speeds in the inclusive dial range', () => {
    expect([0.05, 1, 8].every(isValidSpeed)).toBe(true);
    expect([null, '1', NaN, Infinity, 0.049, 8.01].some(isValidSpeed)).toBe(false);
  });

  it('posts plain commands and forwards typed objects until unsubscribe', () => {
    const host = Object.assign(new EventTarget(), { postMessage: vi.fn() });
    vi.stubGlobal('window', { chrome: { webview: host } });
    const bridge = new NativeBridge();
    expect(bridge.available).toBe(true);
    const command = { type: 'attach', pid: 8, creationTime: '123' } as const;
    bridge.send(command);
    expect(host.postMessage).toHaveBeenCalledWith(command);

    const listener = vi.fn();
    const unsubscribe = bridge.subscribe(listener);
    const message = { type: 'processIcons', icons: {}, extra: true };
    for (const data of [null, 1, '{}', {}, { type: 1 }, message]) {
      host.dispatchEvent(new MessageEvent('message', { data }));
    }
    unsubscribe();
    host.dispatchEvent(new MessageEvent('message', { data: message }));
    expect(listener.mock.calls).toEqual([[message]]);
  });

  it('can render in a browser without a host', () => {
    vi.stubGlobal('window', {});
    const bridge = new NativeBridge();
    expect(bridge.available).toBe(false);
    bridge.send({ type: 'init' });
    bridge.subscribe(vi.fn())();
  });
});
