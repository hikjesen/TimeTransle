import { Dialog } from '@base-ui/react/dialog';
import { NumberField } from '@base-ui/react/number-field';
import { useCallback, useEffect, useEffectEvent, useReducer, useRef, useState } from 'react';

import {
  isValidSpeed, MAXIMUM_SPEED, MINIMUM_SPEED, NativeBridge,
  type AppSettings, type NativeMessage, type ShortcutAction,
} from '../bridge/bridge';
import { ClockDialLift } from '../components/ClockDialLift/ClockDialLift';
import {
  bindShortcut, controllerReducer, createInitialControllerState, presetIndex, selectPreset,
} from '../state/controllerState';
import styles from './App.module.css';

function PauseIcon({ paused }: { paused: boolean }) {
  return paused ? (
    <svg viewBox="0 0 20 20" aria-hidden="true">
      <path d="m7 5 8 5-8 5V5Z" />
    </svg>
  ) : (
    <svg viewBox="0 0 20 20" aria-hidden="true">
      <path d="M6.5 5.5v9M13.5 5.5v9" />
    </svg>
  );
}

function ResetIcon() {
  return (
    <svg viewBox="0 0 20 20" aria-hidden="true">
      <path d="M5.3 6.4A6 6 0 1 1 4 10.2M5.2 3.8v3.1H2.1" />
    </svg>
  );
}

function TargetIcon() {
  return (
    <svg viewBox="0 0 20 20" aria-hidden="true">
      <circle cx="10" cy="10" r="5.5" />
      <circle cx="10" cy="10" r="1.5" />
      <path d="M10 1.8v2.4M10 15.8v2.4M1.8 10h2.4M15.8 10h2.4" />
    </svg>
  );
}

function DetailsIcon() {
  return (
    <svg viewBox="0 0 20 20" aria-hidden="true">
      <path d="M4 5.5h12M4 10h12M4 14.5h12" />
      <circle cx="8" cy="5.5" r="1.4" />
      <circle cx="13" cy="10" r="1.4" />
      <circle cx="7" cy="14.5" r="1.4" />
    </svg>
  );
}

function CloseIcon() {
  return (
    <svg viewBox="0 0 20 20" aria-hidden="true">
      <path d="m6 6 8 8M14 6l-8 8" />
    </svg>
  );
}

const shortcutRows = [
  ['preset1', '预设 1'], ['preset2', '预设 2'], ['preset3', '预设 3'],
  ['togglePause', '暂停 / 继续'], ['step', '暂停微步进'], ['toggleWindow', '显示 / 隐藏窗口'],
  ['saveState', '即时存档'], ['loadState', '即时读档'],
] as const;

const runtimeNames = { generic: 'Win32 时钟', unityMono: 'Unity Mono', unityIl2Cpp: 'Unity IL2CPP' };
const sessionNames = {
  idle: '等待抉择', attaching: '正在连接', attached: '正在翻译',
  elevationRequired: '需要管理员权限', exited: '目标已退出', error: '翻译失败',
};
const effectNames = { applied: '已应用', pending: '等待生效', degraded: '部分生效', failed: '应用失败' };

function SettingNumber({ label, value, min, max, onCommit }: {
  label: string; value: number; min: number; max: number; onCommit: (value: number) => void;
}) {
  return <input key={value} className={styles.settingNumber} type="number" aria-label={label}
    min={min} max={max} step="any" defaultValue={value}
    onKeyDown={event => { if (event.key === 'Enter') event.currentTarget.blur(); }}
    onBlur={({ currentTarget }) => {
      const next = currentTarget.valueAsNumber;
      if (currentTarget.validity.valid && Number.isFinite(next) && next !== value) onCommit(next);
      else currentTarget.value = String(value);
    }} />;
}

export function App() {
  const [bridge] = useState(() => new NativeBridge());
  const [state, dispatch] = useReducer(controllerReducer, bridge.available, createInitialControllerState);
  const [processPickerOpen, setProcessPickerOpen] = useState(false);
  const [detailsOpen, setDetailsOpen] = useState(false);
  const [processQuery, setProcessQuery] = useState('');
  const [showBackground, setShowBackground] = useState(false);
  const [speedDraft, setSpeedDraft] = useState<number | null | undefined>();
  const [recordingAction, setRecordingAction] = useState<ShortcutAction | null>(null);
  const recording = useRef<ShortcutAction | null>(null);

  const attached = state.sessionState === 'attached';
  const canStep = attached && state.desiredPaused && state.appliedPaused === true;
  const targetName = state.target?.windowTitle || state.target?.name;
  const mainStatus = attached && state.effect === 'failed' ? '翻译失败' : sessionNames[state.sessionState];
  const { settings } = state;
  const activeSlotOccupied = state.slots.some(slot => slot.index === state.activeSlot && slot.occupied);
  const savestateStatus = state.savestateBusy ? '正在存读档…'
    : state.savestateErrorText ?? state.savestateNotice;
  const savestateTooltip = state.savestateErrorText && state.savestateErrorDetail
    ? `${state.savestateErrorText}\n${state.savestateErrorDetail}` : savestateStatus;

  function updateSettings(next: AppSettings) {
    dispatch({ type: 'settings', settings: next });
    bridge.send({ type: 'updateSettings', settings: next });
  }

  function setSpeed(speed: number, checkpoint: number | null = null) {
    dispatch({ type: 'setSpeed', speed, checkpoint });
    if (attached) bridge.send({ type: 'setSpeed', speed });
  }

  function setPaused(paused: boolean) {
    dispatch({ type: 'setPaused', paused });
    bridge.send({ type: 'setPaused', paused });
  }

  const cancelRecording = useCallback(() => {
    if (recording.current === null) return;
    recording.current = null;
    setRecordingAction(null);
    bridge.send({ type: 'setShortcutRecording', recording: false });
  }, [bridge]);

  const receive = useEffectEvent((message: NativeMessage) => {
    switch (message.type) {
      case 'shortcutRecorded': {
        const action = recording.current;
        recording.current = null;
        setRecordingAction(null);
        if (action && message.combo) {
          updateSettings({ ...settings, shortcuts: bindShortcut(settings.shortcuts, action, message.combo) });
        }
        break;
      }
      case 'shortcutAction': {
        if (!attached) break;
        if (message.action === 'togglePause') setPaused(!state.desiredPaused);
        else if (message.action === 'step') {
          if (canStep) bridge.send({ type: 'step' });
        } else {
          const { speed, checkpoint } = selectPreset(state, message.action);
          if (state.desiredPaused) setPaused(false);
          setSpeed(speed, checkpoint);
        }
        break;
      }
      default:
        dispatch(message);
        if (message.type === 'status' && message.state === 'elevationRequired') setDetailsOpen(true);
    }
  });

  useEffect(() => {
    const unsubscribe = bridge.subscribe(message => receive(message));
    bridge.send({ type: 'init' });
    return () => {
      unsubscribe();
      cancelRecording();
    };
  }, [bridge, cancelRecording]);

  function openProcessPicker(open: boolean) {
    setProcessPickerOpen(open);
    if (open) {
      setProcessQuery('');
      setShowBackground(false);
      bridge.send({ type: 'listProcesses' });
    }
  }

  function launchSoftware(path?: string) {
    bridge.send(path ? { type: 'launchSoftware', path } : { type: 'launchSoftware' });
    setProcessPickerOpen(false);
  }

  const query = processQuery.trim().toLowerCase();
  const matches = state.processes.filter(p =>
    p.windowTitle.toLowerCase().includes(query) || p.name.toLowerCase().includes(query) || String(p.pid).includes(query));
  const foreground = matches.filter(p => p.hasWindow);
  const background = matches.filter(p => !p.hasWindow);
  const filteredProcesses = showBackground ? foreground.concat(background) : foreground;

  return (
    <main className={styles.shell} data-savestate={state.savestateEnabled || undefined}>
      <header className={styles.header}>
        <div className={styles.identity}>
          <h1>TimeTransle</h1>
          <span
            className={styles.connectionDot}
            data-state={state.connected ? 'ready' : 'disconnected'}
            aria-hidden="true"
          />
        </div>
        <Dialog.Root open={detailsOpen} onOpenChange={open => {
          if (!open) cancelRecording();
          setDetailsOpen(open);
        }}>
          <Dialog.Trigger
            className={styles.iconButton}
            aria-label="打开详细状态与设置"
          >
            <DetailsIcon />
          </Dialog.Trigger>
          <Dialog.Portal>
            <Dialog.Backdrop className={styles.backdrop} />
            <Dialog.Viewport className={styles.dialogViewport}>
              <Dialog.Popup className={`${styles.panel} ${styles.detailsPanel}`}>
                <div className={styles.panelHeader}>
                  <div>
                    <Dialog.Title>详细状态</Dialog.Title>
                    <Dialog.Description>
                      倍率、步进与全局快捷键
                    </Dialog.Description>
                  </div>
                  <Dialog.Close className={styles.iconButton} aria-label="关闭详细状态">
                    <CloseIcon />
                  </Dialog.Close>
                </div>

                <section className={styles.preciseSection}>
                  <label htmlFor="precise-speed">精确倍率</label>
                  <NumberField.Root id="precise-speed" className={styles.numberField}
                    value={speedDraft === undefined ? state.desiredSpeed : speedDraft}
                    min={MINIMUM_SPEED} max={MAXIMUM_SPEED} step={0.05} smallStep={0.01} largeStep={0.5}
                    onValueChange={setSpeedDraft} onValueCommitted={value => {
                      setSpeedDraft(undefined);
                      if (isValidSpeed(value)) setSpeed(value);
                    }}>
                    <NumberField.Group className={styles.numberGroup}>
                      <NumberField.Decrement aria-label="降低倍率">−</NumberField.Decrement>
                      <NumberField.Input aria-label="精确倍率" onKeyDown={event => {
                        if (event.key === 'Enter') event.currentTarget.blur();
                      }} />
                      <span aria-hidden="true">×</span>
                      <NumberField.Increment aria-label="提高倍率">＋</NumberField.Increment>
                    </NumberField.Group>
                  </NumberField.Root>
                </section>

                <dl className={styles.detailsList}>
                  <div><dt>时间后端</dt><dd>{runtimeNames[state.runtime]}</dd></div>
                  <div><dt>目标</dt><dd title={state.target?.name}>{targetName || '未选择'}</dd></div>
                  <div><dt>已应用</dt><dd>{state.appliedSpeed === null ? '—' :
                    `${state.appliedSpeed.toFixed(2)}×${state.appliedPaused ? ' · 已暂停' : ''}`}</dd></div>
                  <div><dt>状态</dt><dd>{attached ? effectNames[state.effect] : mainStatus}</dd></div>
                  <div><dt>存读档</dt><dd>{state.savestateEnabled
                    ? (state.savestateReady ? '已就绪（3 槽）' : '等待渲染器…') : '未启用（需软渲染启动）'}</dd></div>
                  {state.savestateEnabled && state.slots.filter(slot => slot.occupied).map(slot => (
                    <div key={slot.index}>
                      <dt>槽位 {slot.index + 1} · {slot.sizeMb.toFixed(1)} MB · {slot.savedAt.match(/\d{2}:\d{2}:\d{2}/)?.[0] ?? slot.savedAt}</dt>
                      <dd><button className={styles.diagnosticsButton} disabled={state.savestateBusy}
                        aria-label={`清空槽位 ${slot.index + 1}`}
                        onClick={() => bridge.send({ type: 'clearSlot', slot: slot.index })}>清空</button></dd>
                    </div>
                  ))}
                </dl>
                {attached && <button className={styles.diagnosticsButton}
                  onClick={() => bridge.send({ type: 'detach' })}>断开连接</button>}
                {state.sessionState === 'elevationRequired' && (
                  <section className={styles.connectionGate}>
                    <p>{state.errorText}</p>
                    <button onClick={() => bridge.send({ type: 'relaunchElevated' })}>以管理员身份重启 TimeTransle</button>
                  </section>
                )}
                {state.notice && <p className={styles.noticeBox} role="status">{state.notice}</p>}
                {state.errorText && state.sessionState !== 'elevationRequired' && (
                  <div className={styles.errorBox} role="alert">
                    <span>{state.errorCode}</span><p>{state.errorText}</p>
                  </div>
                )}

                <section className={styles.settingsSection}>
                  <h3>暂停微步进</h3>
                  <div className={styles.settingRow}>
                    <span>步进时长</span>
                    <SettingNumber label="步进时长（毫秒）" value={settings.stepMs} min={1} max={1000}
                      onCommit={stepMs => updateSettings({ ...settings, stepMs })} />
                    <span>ms</span>
                    <button className={styles.badge} disabled={!canStep}
                      onClick={() => bridge.send({ type: 'step' })}>单步推进</button>
                  </div>
                  <label className={styles.checkRow}>
                    <input type="checkbox" checked={settings.sleepScaling}
                      onChange={event => updateSettings({ ...settings, sleepScaling: event.target.checked })} />
                    Sleep 缩放
                  </label>
                  <p className={styles.quietNote}>默认关闭，仅在使用固定休眠锁帧的老游戏中开启。</p>
                </section>

                <section className={styles.settingsSection}>
                  <h3>快捷倍率与全局快捷键</h3>
                  {shortcutRows.map(([action, label]) => {
                    const index = action === 'preset1' || action === 'preset2' || action === 'preset3'
                      ? presetIndex[action] : null;
                    const binding = settings.shortcuts[action];
                    const badge = recordingAction === action ? '按键录制中…' : binding?.label ?? '未绑定';
                    return (
                      <div key={action} className={styles.settingRow}>
                        <span>{label}</span>
                        {index !== null && (
                          <SettingNumber label={label + '倍率'} value={settings.presets[index]}
                            min={MINIMUM_SPEED} max={MAXIMUM_SPEED} onCommit={speed => {
                              const presets: AppSettings['presets'] = [...settings.presets];
                              presets[index] = speed;
                              updateSettings({ ...settings, presets });
                            }} />
                        )}
                        <button className={styles.badge} aria-label={label + '快捷键，' + badge}
                          onClick={() => {
                            recording.current = action;
                            setRecordingAction(action);
                            bridge.send({ type: 'setShortcutRecording', recording: true });
                          }}>{badge}</button>
                        <button className={styles.clearBinding} aria-label={'清除' + label + '快捷键'}
                          disabled={!binding} onClick={() => {
                            cancelRecording();
                            updateSettings({ ...settings, shortcuts: { ...settings.shortcuts, [action]: null } });
                          }}>×</button>
                      </div>
                    );
                  })}
                </section>
                <button className={styles.diagnosticsButton}
                  onClick={() => bridge.send({ type: 'openLogs' })}>打开诊断日志文件夹</button>
              </Dialog.Popup>
            </Dialog.Viewport>
          </Dialog.Portal>
        </Dialog.Root>
      </header>

      <section className={styles.dialArea} aria-label="倍率控制">
        <ClockDialLift value={state.desiredSpeed} appliedValue={state.appliedSpeed} paused={state.desiredPaused}
          onPreview={speed => { if (attached) bridge.send({ type: 'setSpeed', speed }); }}
          onCommit={speed => dispatch({ type: 'setSpeed', speed })} />
      </section>

      <div className={styles.targetLine}>
        {targetName && <>
          <span className={styles.targetName} title={state.target?.name}>{targetName}</span>
          <span aria-hidden="true">·</span>
        </>}
        {savestateStatus ? (
          <span className={styles.targetStatus} title={state.savestateBusy ? undefined : savestateTooltip ?? undefined}>
            {savestateStatus}
          </span>
        ) : state.errorText ? (
          <span className={styles.failureWrap}>
            <span className={styles.targetStatus}>{mainStatus}</span>
            <span className={styles.statusTooltip} role="tooltip">{state.errorText}</span>
          </span>
        ) : <span className={styles.targetStatus}>{mainStatus}</span>}
        {state.errorText && <button type="button" className={styles.errorIndicator}
          onClick={() => setDetailsOpen(true)} aria-label="查看错误详情">!</button>}
      </div>

      {(state.savestateEnabled || state.savestateCommitFailed) && (
        <div className={styles.savestateBar} role="group" aria-label="即时存读档">
          {state.slots.map(slot => (
            <button key={slot.index} className={styles.slotPill}
              aria-label={`槽位 ${slot.index + 1}，${slot.occupied ? '已有存档' : '空'}`}
              aria-pressed={state.activeSlot === slot.index} data-occupied={slot.occupied || undefined}
              onClick={() => {
                dispatch({ type: 'selectSlot', slot: slot.index });
                bridge.send({ type: 'selectSlot', slot: slot.index });
              }}>{slot.index + 1}</button>
          ))}
          <button className={styles.toolButton} disabled={!state.savestateReady || state.savestateBusy || state.savestateCommitFailed}
            title={settings.shortcuts.saveState?.label ?? '未绑定快捷键'}
            onClick={() => bridge.send({ type: 'saveState', slot: state.activeSlot })}>存档</button>
          <button className={styles.toolButton}
            disabled={(!state.savestateReady && !state.savestateCommitFailed) || state.savestateBusy || !activeSlotOccupied}
            title={settings.shortcuts.loadState?.label ?? '未绑定快捷键'}
            onClick={() => bridge.send({ type: 'loadState', slot: state.activeSlot })}>读档</button>
        </div>
      )}
      {state.savestateCommitFailed && (
        <div className={styles.errorBox} role="alert">
          <button onClick={() => bridge.send({ type: 'terminateTarget' })}>结束目标进程</button>
        </div>
      )}

      <nav className={styles.toolbar} aria-label="核心控制">
        <button type="button" className={styles.toolButton} disabled={!attached}
          onClick={() => setPaused(!state.desiredPaused)}>
          <PauseIcon paused={state.desiredPaused} />
          <span>{state.desiredPaused ? '继续' : '暂停'}</span>
        </button>
        <button type="button" className={styles.toolButton} onClick={() => {
          dispatch({ type: 'reset' });
          if (attached) bridge.send({ type: 'reset' });
        }}>
          <ResetIcon />
          <span>1×</span>
        </button>
        <Dialog.Root open={processPickerOpen} onOpenChange={openProcessPicker}>
          <Dialog.Trigger className={styles.toolButton}>
            <TargetIcon />
            <span>选择</span>
          </Dialog.Trigger>
          <Dialog.Portal>
            <Dialog.Backdrop className={styles.backdrop} />
            <Dialog.Viewport className={styles.dialogViewport}>
              <Dialog.Popup className={`${styles.panel} ${styles.processPanel}`}>
                <div className={styles.panelHeader}>
                  <div>
                    <Dialog.Title>选择目标程序</Dialog.Title>
                    <Dialog.Description>
                      当前运行且可识别 x86/x64 架构的进程
                    </Dialog.Description>
                  </div>
                  <Dialog.Close className={styles.iconButton} aria-label="关闭进程选择">
                    <CloseIcon />
                  </Dialog.Close>
                </div>
                <div className={styles.launchBox}>
                  <button className={styles.launchButton} onClick={() => launchSoftware()}>软渲染启动游戏…</button>
                  {settings.lastLaunchPath && (
                    <button className={styles.diagnosticsButton} title={settings.lastLaunchPath}
                      onClick={() => launchSoftware(settings.lastLaunchPath)}>
                      重启动 {settings.lastLaunchPath.split(/[\\/]/).pop()}
                    </button>
                  )}
                  <p className={styles.quietNote}>零污染软渲染启动，解锁 3 槽即时存读档</p>
                </div>
                <input
                  className={styles.searchInput}
                  type="search"
                  value={processQuery}
                  onChange={(event) => setProcessQuery(event.target.value)}
                  placeholder="搜索窗口标题、进程名称或 PID"
                  aria-label="搜索进程"
                />
                <label className={styles.checkRow}>
                  <input type="checkbox" checked={showBackground}
                    onChange={event => setShowBackground(event.target.checked)} />
                  显示后台进程
                  {query && !showBackground && background.length > 0 && `（另有 ${background.length} 个匹配）`}
                </label>
                <div className={styles.processList}>
                  {filteredProcesses.length > 0 ? (
                    filteredProcesses.map((process) => (
                      <button
                        type="button"
                        className={styles.processItem}
                        key={`${process.pid}-${process.creationTime}`}
                        onClick={() => {
                          bridge.send({ type: 'attach', pid: process.pid, creationTime: process.creationTime });
                          setProcessPickerOpen(false);
                        }}
                      >
                        {process.icon ? (
                          <img
                            className={styles.processIcon}
                            src={process.icon}
                            alt=""
                            width={28}
                            height={28}
                          />
                        ) : (
                          <span
                            className={styles.processIconFallback}
                            aria-hidden="true"
                          >
                            {(process.windowTitle || process.name).charAt(0)}
                          </span>
                        )}
                        <span className={styles.processName}>
                          {process.windowTitle || process.name}
                        </span>
                        <small>
                          {process.windowTitle && `${process.name} · `}{process.arch} · PID {process.pid}
                        </small>
                      </button>
                    ))
                  ) : (
                    <p className={styles.emptyState}>
                      {state.connected ? '没有匹配的程序' : 'Controller 未连接'}
                    </p>
                  )}
                </div>
              </Dialog.Popup>
            </Dialog.Viewport>
          </Dialog.Portal>
        </Dialog.Root>
      </nav>

      <p className={styles.liveRegion} aria-live="polite">{targetName} {savestateStatus || mainStatus}</p>
    </main>
  );
}
