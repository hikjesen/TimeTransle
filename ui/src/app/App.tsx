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

const tabs = { status: '状态', adjust: '控制', keys: '快捷键' };
type Page = 'home' | 'pick' | keyof typeof tabs;
const edges = ['w', 'e', 'n', 'nw', 'ne', 's', 'sw', 'se'] as const;

const shortcutRows = [
  ['preset1', '预设 1'], ['preset2', '预设 2'], ['preset3', '预设 3'],
  ['togglePause', '暂停 / 继续'], ['step', '单步推进'], ['toggleWindow', '显示 / 隐藏窗口'],
  ['saveState', '即时存档'], ['loadState', '即时读档'],
] as const;

const runtimeNames = { generic: 'Win32 时钟', unityMono: 'Unity Mono', unityIl2Cpp: 'Unity IL2CPP' };
const sessionNames = {
  idle: '未选择程序', attaching: '正在连接', attached: '已连接',
  elevationRequired: '需要管理员权限', exited: '已退出', error: '连接失败',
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
  const [page, setPage] = useState<Page>('home');
  const [confirmEnd, setConfirmEnd] = useState(false);
  const [covered, setCovered] = useState(() =>
    bridge.available && new URLSearchParams(location.search).get('splash') === '1');
  const [revealed, setRevealed] = useState(false);
  const [hoverLocked, setHoverLocked] = useState(covered);
  const [processQuery, setProcessQuery] = useState('');
  const [showBackground, setShowBackground] = useState(false);
  const [speedDraft, setSpeedDraft] = useState<number | null | undefined>();
  const [recordingAction, setRecordingAction] = useState<ShortcutAction | null>(null);
  const recording = useRef<ShortcutAction | null>(null);

  const attached = state.sessionState === 'attached';
  const canStep = attached && state.desiredPaused && state.appliedPaused === true;
  const targetName = state.target?.windowTitle || state.target?.name;
  const mainStatus = !attached ? sessionNames[state.sessionState]
    : state.effect !== 'applied' ? effectNames[state.effect]
    : state.desiredPaused ? '已暂停' : sessionNames.attached;
  const recovery = state.savestateCommitFailed;
  const home = page === 'home' && !recovery;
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
      case 'prepareWindow':
        requestAnimationFrame(() => {
          requestAnimationFrame(() => bridge.send({ type: 'windowPainted' }));
        });
        break;
      case 'revealWindow':
        setCovered(false);
        setRevealed(message.animate !== false);
        break;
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
        if (message.type === 'status') {
          if (message.state === 'elevationRequired') navigate('status');
          if (message.savestateCommitFailed) navigate('home');
          else setConfirmEnd(false);
        }
    }
  });

  useEffect(() => {
    const unsubscribe = bridge.subscribe(message => receive(message));
    bridge.send({ type: 'init' });
    // A hidden WebView can throttle animation frames. Signal readiness from font loading.
    let active = true;
    void document.fonts.ready.then(() => {
      if (!active) return;
      const plain = getComputedStyle(document.documentElement).getPropertyValue('--plain-startup').trim() === '1';
      bridge.send({ type: 'windowReady', plain });
    });
    return () => {
      active = false;
      unsubscribe();
      cancelRecording();
    };
  }, [bridge, cancelRecording]);

  useEffect(() => {
    if (covered || !hoverLocked) return;
    const unlock = () => setHoverLocked(false);
    window.addEventListener('pointermove', unlock);
    window.addEventListener('pointerdown', unlock);
    return () => {
      window.removeEventListener('pointermove', unlock);
      window.removeEventListener('pointerdown', unlock);
    };
  }, [covered, hoverLocked]);

  function navigate(to: Page) {
    cancelRecording();
    setSpeedDraft(undefined);
    if (to === 'pick') {
      setProcessQuery('');
      setShowBackground(false);
      bridge.send({ type: 'listProcesses' });
    }
    setPage(to);
  }

  const escape = useEffectEvent((event: KeyboardEvent) => {
    if (event.key !== 'Escape') return;
    if (recording.current) cancelRecording();
    else if (confirmEnd) setConfirmEnd(false);
    else if (page !== 'home') navigate('home');
  });
  useEffect(() => {
    const onKey = (event: KeyboardEvent) => escape(event);
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, []);

  function launchSoftware(path?: string) {
    bridge.send(path ? { type: 'launchSoftware', path } : { type: 'launchSoftware' });
    navigate('home');
  }

  const query = processQuery.trim().toLowerCase();
  const matches = state.processes.filter(p =>
    p.windowTitle.toLowerCase().includes(query) || p.name.toLowerCase().includes(query) || String(p.pid).includes(query));
  const foreground = matches.filter(p => p.hasWindow);
  const background = matches.filter(p => !p.hasWindow);
  const filteredProcesses = showBackground ? foreground.concat(background) : foreground;

  const statusLine = state.sessionState === 'exited'
    ? (state.savestateNotice ? '已退出 · 存档已失效' : '已退出')
    : state.savestateErrorText ? '存读档失败' : savestateStatus || mainStatus;
  const statusHelp = [targetName, savestateTooltip, state.errorText].filter(Boolean).join('\n');
  const title = recovery ? '即时读档' : page === 'pick' ? '选择程序' : '状态与设置';
  const lastLaunch = settings.lastLaunchPath.split(/[\\/]/).pop();

  return (
    <main className={styles.shell} data-covered={covered || undefined}
      data-revealed={revealed || undefined} inert={covered || undefined}>
      <header className={styles.top}>
        {home ? <h1 className={styles.brand}>TimeTransle</h1> : <>
          {!recovery && <button aria-label="返回表盘" onClick={() => navigate('home')}>
            <svg viewBox="0 0 20 20" aria-hidden="true"><path d="m12 4-6 6 6 6M6 10h11" /></svg>
          </button>}
          <h2>{title}</h2>
        </>}
        <div className={styles.drag} />
        {home && <button aria-label="状态与设置" title="状态与设置" onClick={() => navigate('status')}><DetailsIcon /></button>}
        <i />
        <button aria-label="最小化" onClick={() => bridge.send({ type: 'minimizeWindow' })}>
          <svg viewBox="0 0 20 20" aria-hidden="true"><path d="M4 10h12" /></svg>
        </button>
        <button aria-label="关闭" onClick={() => bridge.send({ type: 'closeWindow' })}><CloseIcon /></button>
      </header>

      {home && <section className={styles.home}>
        <ClockDialLift value={state.desiredSpeed} appliedValue={state.appliedSpeed} paused={state.desiredPaused}
          hoverLocked={hoverLocked}
          onEdit={() => navigate('adjust')}
          onPreview={speed => { if (attached) bridge.send({ type: 'setSpeed', speed }); }}
          onCommit={speed => dispatch({ type: 'setSpeed', speed })} />

        <button className={styles.caption} data-quiet={!attached || undefined} title={statusHelp}
          onClick={() => navigate('status')}>
          {state.target && <span className={styles.name}>{state.target.name}</span>}
          <i />
          <span className={styles.message}>{statusLine}</span>
          <svg viewBox="0 0 16 16" aria-hidden="true"><path d="m6 4 4 4-4 4" /></svg>
        </button>

        {state.savestateEnabled && <div className={styles.slots} role="group" aria-label="即时存读档">
          {state.slots.map(slot => (
            <button key={slot.index} data-slot={slot.index} data-full={slot.occupied || undefined}
              aria-label={`槽位 ${slot.index + 1}，${slot.occupied ? '已有存档' : '空'}`}
              title={slot.occupied ? slot.savedAt : '空槽位'}
              aria-pressed={state.activeSlot === slot.index}
              onClick={() => {
                dispatch({ type: 'selectSlot', slot: slot.index });
                bridge.send({ type: 'selectSlot', slot: slot.index });
              }}>{slot.index + 1}</button>
          ))}
          <i />
          <button disabled={!state.savestateReady || state.savestateBusy}
            title={settings.shortcuts.saveState?.label ?? '未绑定快捷键'}
            onClick={() => bridge.send({ type: 'saveState', slot: state.activeSlot })}>存档</button>
          <button disabled={!state.savestateReady || state.savestateBusy || !activeSlotOccupied}
            title={settings.shortcuts.loadState?.label ?? '未绑定快捷键'}
            onClick={() => bridge.send({ type: 'loadState', slot: state.activeSlot })}>读档</button>
        </div>}

        <nav className={styles.commands} aria-label="核心控制">
          <button disabled={!attached} onClick={() => setPaused(!state.desiredPaused)}>
            <PauseIcon paused={state.desiredPaused} />{state.desiredPaused ? '继续' : '暂停'}
          </button>
          <button title="回到 1× 并继续" onClick={() => {
            dispatch({ type: 'reset' });
            if (attached) bridge.send({ type: 'reset' });
          }}><ResetIcon />复位</button>
          <button onClick={() => navigate('pick')}><TargetIcon />{attached ? '切换程序' : '选择程序'}</button>
        </nav>
      </section>}

      {recovery && <section className={styles.recovery} role="alert">
        <h3>读档中断，程序仍冻结</h3>
        <p>请选择有存档的槽位重试。</p>
        {state.slots.filter(slot => slot.occupied).map(slot =>
          <button key={slot.index} disabled={state.savestateBusy}
            onClick={() => { setConfirmEnd(false); bridge.send({ type: 'loadState', slot: slot.index }); }}>
            读取槽位 {slot.index + 1}<small>{slot.savedAt}</small>
          </button>)}
        {confirmEnd ? <div className={styles.statusActions}>
          <button onClick={() => setConfirmEnd(false)}>取消</button>
          <button disabled={state.savestateBusy} onClick={() => bridge.send({ type: 'terminateTarget' })}>确认结束目标进程</button>
        </div> : <button className={styles.terminate} disabled={state.savestateBusy} onClick={() => setConfirmEnd(true)}>结束目标进程…</button>}
        {savestateTooltip && <p>{savestateTooltip}</p>}
      </section>}

      {!recovery && page === 'pick' && <section className={styles.picker}>
        <div className={styles.search}>
          <svg viewBox="0 0 20 20" aria-hidden="true"><circle cx="8.5" cy="8.5" r="5.5" /><path d="m13 13 4.5 4.5" /></svg>
          <input autoFocus type="search" placeholder="窗口、进程名或 PID" aria-label="搜索程序"
            value={processQuery} onChange={event => setProcessQuery(event.target.value)} />
          <label><input type="checkbox" checked={showBackground} onChange={event => setShowBackground(event.target.checked)} />
            后台进程{query && !showBackground && background.length > 0 && ` (${background.length})`}</label>
        </div>
        <div className={styles.programs}>
          {filteredProcesses.map(process => (
            <button key={process.pid + '-' + process.creationTime} title={process.windowTitle || process.name}
              aria-current={attached && process.pid === state.target?.pid && process.creationTime === state.target.creationTime}
              onClick={() => {
                bridge.send({ type: 'attach', pid: process.pid, creationTime: process.creationTime });
                navigate('home');
              }}>
              {process.icon ? <img src={process.icon} alt="" width="24" height="24" /> :
                <span className={styles.mono}>{(process.windowTitle || process.name).charAt(0)}</span>}
              <span><strong>{process.windowTitle || process.name}</strong>
                <small>{process.windowTitle && process.windowTitle !== process.name && process.name + ' · '}{process.arch} · PID {process.pid}</small></span>
              <i />
            </button>
          ))}
          {!filteredProcesses.length && <p>{state.connected ? '没有匹配的程序' : '控制器未连接'}</p>}
        </div>
        <div className={styles.launch}>
          <button onClick={() => launchSoftware()}>软渲染启动…<small>可用 3 个即时存档槽</small></button>
          {lastLaunch && <button title={settings.lastLaunchPath} onClick={() => launchSoftware(settings.lastLaunchPath)}>
            <span>重启 {lastLaunch}</span>
          </button>}
        </div>
      </section>}

      {!recovery && page !== 'home' && page !== 'pick' && <section className={styles.pref}>
        <nav className={styles.tabs} aria-label="设置分类">
          {(Object.keys(tabs) as Array<keyof typeof tabs>).map(tab =>
            <button key={tab} aria-pressed={tab === page} onClick={() => navigate(tab)}>{tabs[tab]}</button>)}
        </nav>
        <div className={styles.prefbody} key={page}>
          {page === 'status' && <>
            <div className={styles.session}>
              <strong title={targetName}>{state.target?.name || 'TimeTransle'}</strong><span>{mainStatus}</span>
            </div>
            {state.notice && <p role="status">{state.notice}</p>}
            {state.errorText && state.sessionState !== 'exited' && <p role="alert">{state.errorText}</p>}
            {state.sessionState === 'elevationRequired' && <button className={styles.elevate}
              onClick={() => bridge.send({ type: 'relaunchElevated' })}>以管理员身份重启 TimeTransle</button>}
            {savestateStatus && <p role="status">{savestateStatus}</p>}
            <div className={styles.row}><span>时间后端</span><b>{runtimeNames[state.runtime]}</b></div>
            <div className={styles.row}><span>已应用倍率</span><b>{state.appliedSpeed === null ? '—' :
              `${state.appliedSpeed.toFixed(2)}×${state.appliedPaused ? ' · 已暂停' : ''}`}</b></div>
            <div className={styles.row}><span>即时存档</span><b>{state.savestateEnabled
              ? (state.savestateReady ? `已占用 ${state.slots.filter(slot => slot.occupied).length} / 3` : '等待渲染器…')
              : '未启用'}</b></div>
            {state.savestateEnabled && state.slots.filter(slot => slot.occupied).map(slot =>
              <div className={styles.row} key={slot.index}>
                <span>槽位 {slot.index + 1} · {slot.sizeMb.toFixed(1)} MB · {slot.savedAt.match(/\d{2}:\d{2}:\d{2}/)?.[0] ?? slot.savedAt}</span>
                <button disabled={state.savestateBusy} aria-label={`清空槽位 ${slot.index + 1}`}
                  onClick={() => bridge.send({ type: 'clearSlot', slot: slot.index })}>清空</button>
              </div>)}
            <div className={styles.statusActions}>
              <button onClick={() => bridge.send({ type: 'openLogs' })}>诊断日志</button>
              {attached ? <button onClick={() => bridge.send({ type: 'detach' })}>断开连接</button>
                : <button onClick={() => navigate('pick')}>选择程序</button>}
            </div>
            {(state.target || state.errorCode || state.savestateErrorDetail) && <details>
              <summary>诊断详情</summary>
              {state.target && <p>{targetName} · {state.target.arch} · PID {state.target.pid}</p>}
              {state.errorCode && <p>{state.errorCode} · {state.errorText}</p>}
              {state.savestateErrorDetail && <p>{state.savestateErrorDetail}</p>}
            </details>}
          </>}

          {page === 'adjust' && <>
            <div className={styles.adjustLine}>
              <label htmlFor="precise-speed">精确倍率</label>
              <NumberField.Root id="precise-speed"
                value={speedDraft === undefined ? state.desiredSpeed : speedDraft}
                min={MINIMUM_SPEED} max={MAXIMUM_SPEED} step={0.05} smallStep={0.01} largeStep={0.5}
                onValueChange={setSpeedDraft} onValueCommitted={value => {
                  setSpeedDraft(undefined);
                  if (isValidSpeed(value)) setSpeed(value);
                }}>
                <NumberField.Group className={styles.stepper}>
                  <NumberField.Decrement aria-label="降低倍率">−</NumberField.Decrement>
                  <NumberField.Input aria-label="精确倍率" onKeyDown={event => {
                    if (event.key === 'Enter') event.currentTarget.blur();
                  }} />
                  <span aria-hidden="true">×</span>
                  <NumberField.Increment aria-label="提高倍率">＋</NumberField.Increment>
                </NumberField.Group>
              </NumberField.Root>
            </div>
            <div className={styles.adjustLine}>
              <span>步进时长</span>
              <SettingNumber label="步进时长（毫秒）" value={settings.stepMs} min={1} max={1000}
                onCommit={stepMs => updateSettings({ ...settings, stepMs })} />
              <small>ms</small>
              <button className={styles.step} disabled={!canStep}
                onClick={() => bridge.send({ type: 'step' })}>单步推进</button>
            </div>
            <label className={styles.adjustLine}>
              <span>Sleep 缩放</span>
              <input type="checkbox" checked={settings.sleepScaling}
                onChange={event => updateSettings({ ...settings, sleepScaling: event.target.checked })} />
            </label>
            <p>仅在游戏通过固定休眠时间限制帧率时开启。</p>
          </>}

          {page === 'keys' && shortcutRows.map(([action, label]) => {
            const index = action === 'preset1' || action === 'preset2' || action === 'preset3'
              ? presetIndex[action] : null;
            const binding = settings.shortcuts[action];
            const badge = recordingAction === action ? '按键录制中…' : binding?.label ?? '未绑定';
            return (
              <div key={action} className={styles.key}>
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
        </div>
      </section>}

      <div className={styles.live} aria-live="polite">{targetName} {statusLine}</div>
      {edges.map((edge, index) => (
        <div key={edge} className={styles.edge} data-edge={edge}
          onPointerDown={event => {
            if (event.button === 0) {
              event.preventDefault();
              bridge.send({ type: 'startResize', edge: index + 1 });
            }
          }} />
      ))}
    </main>
  );
}
