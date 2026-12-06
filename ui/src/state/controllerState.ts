import {
  DEFAULT_SETTINGS, INITIAL_SPEED,
  type AppSettings, type NativeMessage, type ProcessSummary, type ShortcutAction,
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
}

export function createInitialControllerState(connected: boolean): ControllerState {
  return {
    connected, sessionState: 'idle', target: null,
    desiredSpeed: INITIAL_SPEED, appliedSpeed: null, desiredPaused: false, appliedPaused: null,
    sleepScaling: false, runtime: 'generic', effect: 'applied',
    processes: [], settings: DEFAULT_SETTINGS, speedCheckpoint: null,
    errorCode: null, errorText: null, notice: null,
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
    case 'reset':
      return { ...state, desiredSpeed: INITIAL_SPEED, desiredPaused: false, speedCheckpoint: null };
    case 'elevationCancelled':
      return { ...state, notice: '已取消管理员权限请求。' };
    default:
      return state;
  }
}
