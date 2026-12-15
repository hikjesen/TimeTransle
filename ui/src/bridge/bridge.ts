export const MINIMUM_SPEED = 0.05;
export const INITIAL_SPEED = 1;
export const MAXIMUM_SPEED = 8;

export function isValidSpeed(value: unknown): value is number {
  return typeof value === 'number' && value >= MINIMUM_SPEED && value <= MAXIMUM_SPEED;
}

export interface TargetSummary {
  pid: number;
  creationTime: string;
  name: string;
  windowTitle: string;
  arch: 'x86' | 'x64';
}

export interface ProcessSummary extends TargetSummary {
  hasWindow: boolean;
  icon: string;
}

export interface ShortcutCombo {
  modifiers: number[];
  key: number;
  label: string;
}

export type ShortcutAction = 'preset1' | 'preset2' | 'preset3' | 'togglePause' | 'step' | 'toggleWindow'
  | 'saveState' | 'loadState';
export type ShortcutBindings = Record<ShortcutAction, ShortcutCombo | null>;

export interface AppSettings {
  presets: [number, number, number];
  stepMs: number;
  sleepScaling: boolean;
  lastLaunchPath: string;
  shortcuts: ShortcutBindings;
}

function defaultCombo(key: number, name: string): ShortcutCombo {
  return { modifiers: [0xc0], key, label: '` + ' + name };
}

export const DEFAULT_SETTINGS: AppSettings = {
  presets: [1, 0.4, 2.5],
  stepMs: 16.67,
  sleepScaling: false,
  lastLaunchPath: '',
  shortcuts: {
    preset1: defaultCombo(0x70, 'F1'),
    preset2: defaultCombo(0x71, 'F2'),
    preset3: defaultCombo(0x72, 'F3'),
    togglePause: defaultCombo(0x73, 'F4'),
    step: defaultCombo(0x75, 'F6'),
    toggleWindow: defaultCombo(0x1b, 'Esc'),
    saveState: defaultCombo(0x74, 'F5'),
    loadState: defaultCombo(0x78, 'F9'),
  },
};

export type UiMessage =
  | { type: 'minimizeWindow' | 'closeWindow' | 'windowPainted' }
  | { type: 'windowReady'; plain?: boolean }
  | { type: 'startResize'; edge: number }
  | { type: 'init' | 'listProcesses' | 'detach' | 'step' | 'reset' | 'relaunchElevated' | 'openLogs' | 'terminateTarget' }
  | { type: 'attach'; pid: number; creationTime: string }
  | { type: 'launchSoftware'; path?: string }
  | { type: 'selectSlot' | 'saveState' | 'loadState' | 'clearSlot'; slot: number }
  | { type: 'setSpeed'; speed: number }
  | { type: 'setPaused'; paused: boolean }
  | { type: 'updateSettings'; settings: AppSettings }
  | { type: 'setShortcutRecording'; recording: boolean };

export interface SavestateSlotSummary {
  index: number;
  occupied: boolean;
  sizeMb: number;
  lastMs: number;
  savedAt: string;
}

export interface StatusMessage {
  type: 'status';
  state: 'idle' | 'attaching' | 'attached' | 'elevationRequired' | 'exited' | 'error';
  target: TargetSummary | null;
  speed: number;
  paused: boolean;
  sleepScaling: boolean;
  runtime: 'generic' | 'unityMono' | 'unityIl2Cpp';
  effect: 'applied' | 'pending' | 'degraded' | 'failed';
  error: string | null;
  savestateEnabled?: boolean;
  savestateReady?: boolean;
  savestateBusy?: boolean;
  activeSlot?: number;
  slots?: SavestateSlotSummary[];
  savestateNotice?: string | null;
  savestateError?: string | null;
  savestateErrorDetail?: string | null;
  savestateHealthFlags?: number;
  savestateCommitFailed?: boolean;
}

export type NativeMessage =
  | { type: 'prepareWindow' }
  | { type: 'revealWindow'; animate?: boolean }
  | StatusMessage
  | { type: 'processList'; processes: ProcessSummary[] }
  | { type: 'processIcons'; icons: Record<string, string> }
  | { type: 'settings'; settings: AppSettings }
  | { type: 'shortcutRecorded'; combo: ShortcutCombo | null }
  | { type: 'shortcutAction'; action: Exclude<ShortcutAction, 'toggleWindow' | 'saveState' | 'loadState'> }
  | { type: 'elevationCancelled' };

type MessageHandler = (event: MessageEvent<unknown>) => void;

declare global {
  interface Window {
    chrome?: { webview?: {
      postMessage(message: UiMessage): void;
      addEventListener(type: 'message', handler: MessageHandler): void;
      removeEventListener(type: 'message', handler: MessageHandler): void;
    } };
  }
}

export class NativeBridge {
  private readonly host = window.chrome?.webview;
  readonly available = !!this.host;

  send(message: UiMessage) {
    this.host?.postMessage(message);
  }

  subscribe(listener: (message: NativeMessage) => void) {
    const handler: MessageHandler = ({ data }) => {
      if (typeof data === 'object' && data !== null && 'type' in data && typeof data.type === 'string') {
        listener(data as NativeMessage);
      }
    };
    this.host?.addEventListener('message', handler);
    return () => this.host?.removeEventListener('message', handler);
  }
}
