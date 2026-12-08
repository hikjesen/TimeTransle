import { describe, expect, it } from 'vitest';
import { DEFAULT_SETTINGS, type StatusMessage, type ProcessSummary } from '../bridge/bridge';
import { bindShortcut, controllerReducer as reduce, createInitialControllerState, selectPreset } from './controllerState';

const initial = createInitialControllerState(false);
const game: ProcessSummary = {
  pid: 7, creationTime: '132400000000000007', arch: 'x64',
  name: 'game.exe', windowTitle: 'Game', hasWindow: true, icon: '',
};
const status: StatusMessage = {
  type: 'status', state: 'attached', target: game, speed: 1, paused: false,
  runtime: 'generic', effect: 'applied', sleepScaling: false, error: null,
};

describe('controller state', () => {
  it('tracks connection, attachment, applied clock and detach', () => {
    const connecting = reduce(initial, { ...status, state: 'attaching' });
    expect(connecting).toMatchObject({ connected: true, sessionState: 'attaching', appliedSpeed: null });
    const attached = reduce(connecting, {
      ...status, speed: 2, paused: true, runtime: 'unityIl2Cpp', effect: 'degraded', sleepScaling: true,
    });
    expect(attached).toMatchObject({
      sessionState: 'attached', target: game, desiredSpeed: 2, appliedSpeed: 2,
      desiredPaused: true, appliedPaused: true, runtime: 'unityIl2Cpp', effect: 'degraded', sleepScaling: true,
    });
    expect(reduce(attached, { ...status, state: 'idle', target: null })).toMatchObject({
      sessionState: 'idle', target: null, appliedSpeed: null, appliedPaused: null,
    });
  });

  it('merges late icons by PID without moving or adding processes', () => {
    const processes = [game, { ...game, pid: 2, icon: 'old' }];
    const listed = reduce(initial, { type: 'processList', processes });
    const next = reduce(listed, { type: 'processIcons', icons: { '2': 'new', '9': 'gone' } });
    expect(next.processes).toEqual([game, { ...processes[1], icon: 'new' }]);
    expect(next.processes[0]).toBe(game);
    expect(listed.processes[1]?.icon).toBe('old');
  });

  it('uses configured presets and restores the previous speed after acknowledgement', () => {
    const attached = reduce(initial, { ...status, speed: 1.25 });
    const configured = reduce(attached, {
      type: 'settings', settings: { ...DEFAULT_SETTINGS, presets: [3, 4, 5] },
    });
    const first = selectPreset(configured, 'preset2');
    expect(first).toEqual({ speed: 4, checkpoint: 1.25 });
    const pending = reduce(configured, { type: 'setSpeed', ...first });
    expect(pending.appliedSpeed).toBe(1.25);
    const applied = reduce(pending, { ...status, speed: 4 });
    const back = selectPreset(applied, 'preset2');
    expect(back).toEqual({ speed: 1.25, checkpoint: null });
    expect(reduce(applied, { type: 'setSpeed', ...back }).desiredSpeed).toBe(1.25);
    expect(reduce(applied, { type: 'reset' }).speedCheckpoint).toBeNull();
    expect(reduce(applied, { type: 'setSpeed', speed: 2 }).speedCheckpoint).toBeNull();
  });

  it('loads native defaults and updates step, Sleep and bindings', () => {
    expect(initial.settings).toMatchObject({ presets: [1, 0.4, 2.5], stepMs: 16.67, sleepScaling: false });
    expect(initial.settings).toMatchObject({
      lastLaunchPath: '',
      shortcuts: {
        saveState: { modifiers: [0xc0], key: 0x74, label: '` + F5' },
        loadState: { modifiers: [0xc0], key: 0x78, label: '` + F9' },
      },
    });
    const shortcuts = bindShortcut(initial.settings.shortcuts, 'step', {
      modifiers: [0xc0], key: 0x70, label: '新标签',
    });
    expect(shortcuts.preset1).toBeNull();
    expect(shortcuts.step?.key).toBe(0x70);
    expect(shortcuts.toggleWindow).toBe(initial.settings.shortcuts.toggleWindow);
    const settings = { ...DEFAULT_SETTINGS, shortcuts, stepMs: 20, sleepScaling: true, lastLaunchPath: 'C:\\th08.exe' };
    expect(reduce(initial, { type: 'settings', settings })).toMatchObject({ settings, sleepScaling: true });
  });

  it('selects a slot locally and applies native savestate updates', () => {
    const legacy = reduce(initial, status);
    expect(legacy).toMatchObject({
      savestateEnabled: false, savestateReady: false, savestateBusy: false, activeSlot: 0,
      savestateNotice: null, savestateErrorText: null,
      slots: [0, 1, 2].map(index => ({ index, occupied: false, sizeMb: 0, lastMs: 0, savedAt: '' })),
    });
    const selected = reduce(legacy, { type: 'selectSlot', slot: 1 });
    expect(selected.activeSlot).toBe(1);
    const busy = reduce(selected, { ...status, savestateEnabled: true, savestateReady: true, savestateBusy: true });
    expect(busy).toMatchObject({ activeSlot: 1, savestateEnabled: true, savestateReady: true, savestateBusy: true });
    const slots = [...busy.slots];
    slots[2] = { index: 2, occupied: true, sizeMb: 24, lastMs: 80, savedAt: '12:34:56' };
    const saved = reduce(busy, { ...status, activeSlot: 2, slots, savestateBusy: false, savestateNotice: '已存档' });
    expect(saved).toMatchObject({ activeSlot: 2, slots, savestateBusy: false, savestateNotice: '已存档' });
    const failed = reduce(saved, { ...status, savestateNotice: null, savestateError: 'SAVESTATE_FAILED' });
    expect(failed).toMatchObject({ slots, savestateNotice: null, savestateErrorText: '存读档操作失败，目标状态保持不变。' });
    expect(reduce(failed, status).savestateErrorText).toBe(failed.savestateErrorText);
    expect(reduce(failed, { ...status, savestateEnabled: false, savestateReady: false, savestateError: null }))
      .toMatchObject({ savestateEnabled: false, savestateReady: false, savestateErrorText: null });
  });

  it('keeps the elevation target after cancellation and clears the notice on status', () => {
    const gated = reduce(initial, { ...status, state: 'elevationRequired', error: 'ELEVATION_REQUIRED' });
    const cancelled = reduce(gated, { type: 'elevationCancelled' });
    expect(cancelled).toMatchObject({
      sessionState: 'elevationRequired', target: game, notice: '已取消管理员权限请求。',
      errorCode: 'ELEVATION_REQUIRED', errorText: '目标程序需要管理员权限。',
    });
    expect(reduce(cancelled, status)).toMatchObject({ errorCode: null, errorText: null, notice: null });
  });

  it('reports errors and target exit without showing an applied clock', () => {
    const error = reduce(initial, { ...status, state: 'error', error: 'PIPE_DISCONNECTED' });
    expect(error).toMatchObject({ errorText: '与目标程序的连接已断开。', appliedSpeed: null });
    const exited = reduce(error, { ...status, state: 'exited', error: 'TARGET_EXITED' });
    expect(exited).toMatchObject({ sessionState: 'exited', appliedPaused: null, errorText: '目标程序已退出。' });
  });
});
