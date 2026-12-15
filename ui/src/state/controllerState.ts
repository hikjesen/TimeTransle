import {
  DEFAULT_SETTINGS, INITIAL_SPEED,
  type AppSettings, type NativeMessage, type ProcessSummary, type SavestateSlotSummary, type ShortcutAction,
  type ShortcutBindings, type ShortcutCombo, type StatusMessage,
} from '../bridge/bridge';

export interface ControllerState {
  connected: boolean;
  sessionState: StatusMessage['state'];
  target: StatusMessage['target'];
  desiredSpeed: number;
  appliedSpeed: number | null;
  desiredPaused: boolean;
  appliedPaused: boolean | null;
  sleepScaling: boolean;
  runtime: StatusMessage['runtime'];
  effect: StatusMessage['effect'];
  processes: ProcessSummary[];
  settings: AppSettings;
  speedCheckpoint: number | null;
  errorCode: string | null;
  errorText: string | null;
  notice: string | null;
  savestateEnabled: boolean;
  savestateReady: boolean;
  savestateBusy: boolean;
  activeSlot: number;
  slots: SavestateSlotSummary[];
  savestateNotice: string | null;
  savestateErrorText: string | null;
  savestateErrorDetail: string | null;
  savestateHealthFlags: number;
  savestateCommitFailed: boolean;
}

export function createInitialControllerState(connected: boolean): ControllerState {
  return {
    connected, sessionState: 'idle', target: null,
    desiredSpeed: INITIAL_SPEED, appliedSpeed: null, desiredPaused: false, appliedPaused: null,
    sleepScaling: false, runtime: 'generic', effect: 'applied',
    processes: [], settings: DEFAULT_SETTINGS, speedCheckpoint: null,
    errorCode: null, errorText: null, notice: null,
    savestateEnabled: false, savestateReady: false, savestateBusy: false, activeSlot: 0,
    slots: [0, 1, 2].map(index => ({ index, occupied: false, sizeMb: 0, lastMs: 0, savedAt: '' })),
    savestateNotice: null, savestateErrorText: null, savestateErrorDetail: null,
    savestateHealthFlags: 0, savestateCommitFailed: false,
  };
}

const errors: Record<string, string> = {
  INVALID_ARGUMENT: '参数无效。',
  ACCESS_DENIED: '没有访问目标进程的权限。',
  PROTECTED_PROCESS: '无法连接受保护的进程。',
  CRITICAL_PROCESS: '无法连接系统关键进程。',
  ELEVATION_REQUIRED: '目标程序需要管理员权限。',
  TARGET_EXITED: '目标程序已退出。',
  ARCH_UNSUPPORTED: '不支持目标程序的架构。',
  DLL_NOT_FOUND: '找不到时钟组件。',
  DLL_LOAD_FAILED: '无法加载时钟组件。',
  HOOK_INIT_FAILED: '时钟挂钩初始化失败。',
  PIPE_DISCONNECTED: '与目标程序的连接已断开。',
  TIMEOUT: '目标程序响应超时。',
  ALREADY_ATTACHED: '目标程序已有连接。',
  INTERNAL_ERROR: '控制器发生内部错误。',
  SAVESTATE_UNAVAILABLE: '当前目标未启用软渲染存读档，请通过“软渲染启动”打开游戏。',
  SAVESTATE_FAILED: '存读档操作失败，目标状态保持不变。',
  SAVESTATE_BUSY: '目标正忙（系统锁占用中），请稍后再按。',
  SAVESTATE_VA_CONFLICT: '内存地址已被占用，已拒绝读档以保护当前进程。',
  SAVESTATE_DIB_CHANGED: '窗口尺寸或全屏状态已变化，请恢复原状后再读档。',
  SAVESTATE_SYS_HEAP_BREACHED: '系统堆隔离已耗尽，请重启游戏后再使用存读档。',
  SAVESTATE_FOREIGN_AUDIO: '检测到系统音频组件加载，已禁用存读档以防闪退。',
  SAVESTATE_MIDI_ACTIVE: '当前使用 MIDI 音频模式，请切换为 WAV 音频后再使用存读档。',
  SAVESTATE_PIN_FULL: '内存锚定表已满，请清空不需要的槽位后重试。',
  SAVESTATE_COMMIT_FAILED: '读档写入中断，目标已保持冻结；可尝试读取其他槽位或结束进程。',
  LAUNCH_FAILED: '无法以软渲染模式启动所选程序。',
  RUNTIME_MISSING: '缺少软渲染运行时（runtime/dxvk 或 runtime/mesa）。',
};

export const presetIndex = { preset1: 0, preset2: 1, preset3: 2 } as const;
type PresetAction = keyof typeof presetIndex;

export function selectPreset(state: ControllerState, action: PresetAction) {
  const speed = state.settings.presets[presetIndex[action]];
  if (Math.abs(state.desiredSpeed - speed) < 0.000001) {
    return { speed: state.speedCheckpoint ?? speed, checkpoint: null };
  }
  return { speed, checkpoint: state.desiredSpeed };
}

export function bindShortcut(bindings: ShortcutBindings, action: ShortcutAction, combo: ShortcutCombo) {
  const next = { ...bindings };
  for (const other of Object.keys(next) as ShortcutAction[]) {
    const bound = next[other];
    if (bound?.key === combo.key && bound.modifiers.length === combo.modifiers.length &&
        bound.modifiers.every(key => combo.modifiers.includes(key))) {
      next[other] = null;
    }
  }
  next[action] = combo;
  return next;
}

type Action =
  | Exclude<NativeMessage, { type: 'shortcutRecorded' | 'shortcutAction' }>
  | { type: 'setSpeed'; speed: number; checkpoint?: number | null }
  | { type: 'setPaused'; paused: boolean }
  | { type: 'selectSlot'; slot: number }
  | { type: 'reset' };

export function controllerReducer(state: ControllerState, action: Action): ControllerState {
  switch (action.type) {
    case 'status': {
      const attached = action.state === 'attached';
      return {
        ...state, connected: true, sessionState: action.state, target: action.target,
        desiredSpeed: action.speed, appliedSpeed: attached ? action.speed : null,
        desiredPaused: action.paused, appliedPaused: attached ? action.paused : null,
        speedCheckpoint: attached ? state.speedCheckpoint : null,
        sleepScaling: action.sleepScaling, runtime: action.runtime, effect: action.effect,
        errorCode: action.error, errorText: action.error && (errors[action.error] ?? action.error),
        notice: null,
        savestateEnabled: action.savestateEnabled ?? state.savestateEnabled,
        savestateReady: action.savestateReady ?? state.savestateReady,
        savestateBusy: action.savestateBusy ?? state.savestateBusy,
        activeSlot: action.activeSlot ?? state.activeSlot,
        slots: action.slots ?? state.slots,
        savestateNotice: action.savestateNotice === undefined ? state.savestateNotice : action.savestateNotice,
        savestateErrorText: action.savestateError === undefined ? state.savestateErrorText :
          action.savestateError && (errors[action.savestateError] ?? action.savestateError),
        savestateErrorDetail: action.savestateErrorDetail === undefined && action.savestateError === undefined
          ? state.savestateErrorDetail : action.savestateErrorDetail ?? null,
        savestateHealthFlags: action.savestateHealthFlags ?? state.savestateHealthFlags,
        savestateCommitFailed: action.savestateCommitFailed ?? state.savestateCommitFailed,
      };
    }
    case 'processList':
      return { ...state, processes: action.processes };
    case 'processIcons':
      return { ...state, processes: state.processes.map(process => {
        const icon = action.icons[String(process.pid)];
        return icon === undefined ? process : { ...process, icon };
      }) };
    case 'settings':
      return { ...state, settings: action.settings,
        sleepScaling: state.sessionState === 'attached' ? state.sleepScaling : action.settings.sleepScaling };
    case 'setSpeed':
      return { ...state, desiredSpeed: action.speed, speedCheckpoint: action.checkpoint ?? null };
    case 'setPaused':
      return { ...state, desiredPaused: action.paused };
    case 'selectSlot':
      return { ...state, activeSlot: action.slot };
    case 'reset':
      return { ...state, desiredSpeed: INITIAL_SPEED, desiredPaused: false, speedCheckpoint: null };
    case 'elevationCancelled':
      return { ...state, notice: '已取消管理员权限请求。' };
    default:
      return state;
  }
}
