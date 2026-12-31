// Pure Web Gamepad helpers and a zero-idle-cost controller listener shared by the Editor and
// Timeline pages. No React or Tauri imports, so Timeline stays lean and everything is unit-tested.
import { tr } from './l10n.ts'

export interface HintPair {
  key: string
  verb: string
}

/** Standard W3C Gamepad button indices (Xbox / PlayStation / Switch standard mapping). */
export const PAD = {
  A: 0,
  B: 1,
  X: 2,
  Y: 3,
  LB: 4,
  RB: 5,
  LT: 6,
  RT: 7,
  VIEW: 8,
  MENU: 9,
  LS: 10,
  RS: 11,
  DPAD_UP: 12,
  DPAD_DOWN: 13,
  DPAD_LEFT: 14,
  DPAD_RIGHT: 15,
} as const

/** Deadzone + quadratic curve for silky analog stick control (zero drift at rest, fine center precision). */
export function stickAxis(raw: number, deadzone = 0.22): number {
  const mag = Math.abs(raw)
  if (!Number.isFinite(raw) || mag <= deadzone) return 0
  const norm = Math.min(1, (mag - deadzone) / (1 - deadzone))
  return Math.sign(raw) * norm * norm
}

/** Smooth analog scrub velocity in seconds for a frame delta `dtSec`. */
export function scrubDeltaSeconds(leftX: number, rightX: number, dtSec: number, fastSpanSec = 18, fineSpanSec = 2.5): number {
  if (dtSec <= 0) return 0
  const fast = stickAxis(leftX) * fastSpanSec * dtSec
  const fine = stickAxis(rightX) * fineSpanSec * dtSec
  return fast + fine
}

/** Detects rising and falling button edges between two boolean snapshots. */
export function buttonEdges(prev: readonly boolean[], next: readonly boolean[]): { pressed: number[]; released: number[] } {
  const pressed: number[] = []
  const released: number[] = []
  const n = Math.max(prev.length, next.length)
  for (let i = 0; i < n; i++) {
    const was = Boolean(prev[i])
    const now = Boolean(next[i])
    if (now && !was) pressed.push(i)
    else if (!now && was) released.push(i)
  }
  return { pressed, released }
}

/** Keyboard hints for the Editor footer bar. */
export function editorHints(): HintPair[] {
  return [
    { key: 'space', verb: tr('play') },
    { key: '\u2190\u2192', verb: tr('seek') },
    { key: ', .', verb: tr('frame') },
    { key: 's', verb: tr('split') },
    { key: 'i/o', verb: tr('in·out') },
    { key: 'del', verb: tr('remove') },
    { key: 'ctrl+z', verb: tr('undo') },
    { key: '?', verb: tr('shortcuts') },
  ]
}

/** Separate keycaps for alternatives, with a shared modifier for a chord. */
export interface TimelineHint {
  key: string | string[]
  modifier?: string
  verb: string
  kind?: 'primary' | 'transport'
}

export function timelineHints(controller: boolean, clipOpen: boolean, trimming = false): TimelineHint[] {
  if (trimming) {
    return controller ? [
      { key: 'LS', verb: tr('move') },
      { key: 'RS', verb: tr('fine') },
      { key: 'd-pad ←→', verb: tr('frame') },
      { key: ['LB', 'RB'], verb: tr('1 sec') },
      { key: 'B', verb: tr('undo trim') },
    ] : [
      { key: ['←', '→'], verb: tr('1 sec') },
      { modifier: 'shift', key: ['←', '→'], verb: tr('10 sec') },
      { key: [',', '.'], verb: tr('frame') },
      { key: 'esc', verb: tr('undo trim') },
    ]
  }
  if (clipOpen) {
    return [
      { key: controller ? 'LT' : '1', verb: tr('hold start') },
      { key: controller ? 'RT' : '2', verb: tr('hold end') },
      { key: controller ? 'a' : 'space', verb: tr('preview'), kind: 'transport' },
      { key: controller ? 'x' : 'enter', verb: controller ? tr('save clip') : tr('save'), kind: 'primary' },
      { key: controller ? 'LS press' : 's', verb: tr('options') },
      { key: controller ? 'y' : 'e', verb: tr('edit') },
      { key: controller ? 'B' : 'esc', verb: tr('cancel') },
    ]
  }
  if (controller) {
    return [
      { key: 'a', verb: tr('play'), kind: 'transport' },
      { key: 'ls', verb: tr('scrub') },
      { key: 'rs', verb: tr('zoom') },
      { key: 'dpad', verb: tr('frame') },
      { key: 'x', verb: tr('clip'), kind: 'primary' },
      { key: ['lb', 'rb'], verb: '±10s' },
      { key: 'y', verb: tr('mark') },
      { key: 'menu', verb: tr('live') },
      { key: 'b', verb: tr('back') },
    ]
  }
  return [
    { key: 'space', verb: tr('play'), kind: 'transport' },
    { key: ['←', '→'], verb: tr('seek') },
    { key: [',', '.'], verb: tr('frame') },
    { key: 'c', verb: tr('clip'), kind: 'primary' },
    { key: 'm', verb: tr('mark') },
    { key: 'l', verb: tr('live') },
    { key: ['−', '+'], verb: tr('zoom') },
    { key: 'esc', verb: tr('back') },
  ]
}

export interface GamepadFrame {
  pressed: number[]
  released: number[]
  held: boolean[]
  lx: number
  ly: number
  rx: number
  ry: number
  dtSec: number
}

/** Where the pads are read from: the browser, or the engine on Linux. */
export interface PadSource {
  pads(): Pick<Gamepad, 'buttons' | 'axes'>[]
  /** Calls back when a pad comes or goes; returns what ends it. */
  subscribe(changed: () => void): () => void
}

const browserPads: PadSource = {
  pads: () => {
    if (typeof navigator === 'undefined' || typeof navigator.getGamepads !== 'function') return []
    return [...navigator.getGamepads()].filter((pad): pad is Gamepad => Boolean(pad?.connected))
  },
  subscribe: (changed) => {
    window.addEventListener('gamepadconnected', changed)
    window.addEventListener('gamepaddisconnected', changed)
    return () => {
      window.removeEventListener('gamepadconnected', changed)
      window.removeEventListener('gamepaddisconnected', changed)
    }
  },
}

/** The engine's `pad.frame`: every pad as one, up and right positive. */
export interface EnginePadFrame {
  pads: number
  buttons: number
  lt: number
  rt: number
  lx: number
  ly: number
  rx: number
  ry: number
}

/**
 * Pads read by the engine. WebKitGTK stops answering for good at the first button press once a page has touched its
 * Gamepad API (a listener is enough), so on Linux nothing here may do that. `watch` asks the engine for frames; it
 * forgets a page after 10 seconds, so a page that has the focus asks again.
 */
export function enginePads(watch: (on: boolean) => void): PadSource & { feed(frame: EnginePadFrame): void } {
  let pad: Pick<Gamepad, 'buttons' | 'axes'> | undefined
  let changed = () => {}
  return {
    pads: () => (pad ? [pad] : []),
    feed: (frame) => {
      const had = Boolean(pad)
      pad = frame.pads > 0 ? {
        buttons: Array.from({ length: 16 }, (_, i) => {
          const pressed = Boolean(frame.buttons & (1 << i))
          return { pressed, touched: pressed, value: i === PAD.LT ? frame.lt : i === PAD.RT ? frame.rt : Number(pressed) }
        }),
        axes: [frame.lx, -frame.ly, frame.rx, -frame.ry],
      } : undefined
      if (had !== Boolean(pad)) changed()
    },
    subscribe: (callback) => {
      changed = callback
      let on = false
      const update = () => {
        const want = document.visibilityState === 'visible' && document.hasFocus()
        if (want || on) watch(want)
        on = want
        if (!want && pad) {
          pad = undefined
          changed()
        }
      }
      window.addEventListener('focus', update)
      window.addEventListener('blur', update)
      document.addEventListener('visibilitychange', update)
      const again = window.setInterval(update, 4000)
      update()
      return () => {
        window.removeEventListener('focus', update)
        window.removeEventListener('blur', update)
        document.removeEventListener('visibilitychange', update)
        window.clearInterval(again)
        changed = () => {}
        if (on) watch(false)
      }
    },
  }
}

/**
 * Starts a low-overhead controller watcher that only runs requestAnimationFrame while a gamepad
 * is connected and the page is visible. Calls `onConnection` immediately and on connect/disconnect.
 */
export function watchGamepads(
  onConnection: (connected: boolean) => void,
  onFrame: (frame: GamepadFrame) => void,
  source: PadSource = browserPads,
): () => void {
  let disposed = false
  let raf = 0
  let lastTime = 0
  let connected = false
  let previous: boolean[] | undefined
  let stickMoving = false
  const dpadRepeatAt = new Map<number, number>()

  const syncConnection = (has: boolean) => {
    if (has === connected) return
    connected = has
    onConnection(has)
  }

  const stopLoop = () => {
    if (raf) cancelAnimationFrame(raf)
    raf = 0
    lastTime = 0
    previous = undefined
    stickMoving = false
    dpadRepeatAt.clear()
  }

  const tick = (now: number) => {
    raf = 0
    if (disposed) return
    const pads = source.pads()
    if (pads.length === 0) {
      stopLoop()
      syncConnection(false)
      return
    }
    syncConnection(true)
    const dtSec = lastTime > 0 ? Math.min(0.1, (now - lastTime) / 1000) : 0
    lastTime = now

    if (document.visibilityState === 'visible') {
      // Use one logical pad. Releasing either trigger must reach the viewer even if both sticks
      // are at rest, and two controllers pressing Save together still count as one press.
      const held: boolean[] = []
      let lx = 0, ly = 0, rx = 0, ry = 0
      for (const pad of pads) {
        pad.buttons.forEach((button, i) => {
          // A partial squeeze near the threshold must not pick up and drop a handle repeatedly.
          held[i] ||= i === PAD.LT || i === PAD.RT ? button.value > (previous?.[i] ? 0.22 : 0.35) : button.pressed
        })
        const alx = pad.axes[0] ?? 0
        const aly = pad.axes[1] ?? 0
        const arx = pad.axes[2] ?? 0
        const ary = pad.axes[3] ?? 0
        if (Math.abs(alx) > Math.abs(lx)) lx = alx
        if (Math.abs(aly) > Math.abs(ly)) ly = aly
        if (Math.abs(arx) > Math.abs(rx)) rx = arx
        if (Math.abs(ary) > Math.abs(ry)) ry = ary
      }
      const { pressed, released } = buttonEdges(previous ?? held, held)
      previous = held
      for (const btn of released) dpadRepeatAt.delete(btn)
      for (const btn of pressed) {
        if (btn >= PAD.DPAD_UP && btn <= PAD.DPAD_RIGHT) dpadRepeatAt.set(btn, now + 260)
      }
      for (const [btn, due] of dpadRepeatAt) {
        if (held[btn] && now >= due) {
          pressed.push(btn)
          dpadRepeatAt.set(btn, now + 65)
        }
      }
      const moving = stickAxis(lx) !== 0 || stickAxis(ly) !== 0 || stickAxis(rx) !== 0 || stickAxis(ry) !== 0
      if (pressed.length || released.length || moving || stickMoving) {
        onFrame({ pressed, released, held, lx, ly, rx, ry, dtSec })
      }
      stickMoving = moving
    }
    raf = requestAnimationFrame(tick)
  }

  const startIfPresent = () => {
    const has = source.pads().length > 0
    syncConnection(has)
    if (has && !raf && !disposed) raf = requestAnimationFrame(tick)
    if (!has) stopLoop()
  }

  const onVisibility = () => {
    if (document.visibilityState === 'visible') startIfPresent()
    else stopLoop()
  }
  const unsubscribe = source.subscribe(startIfPresent)
  document.addEventListener('visibilitychange', onVisibility)
  // Poll once right away (and once after 500 ms for WebView2 initial enumeration) without spinning when idle.
  startIfPresent()
  const initialProbe = window.setTimeout(startIfPresent, 500)
  onConnection(connected)

  return () => {
    disposed = true
    window.clearTimeout(initialProbe)
    stopLoop()
    unsubscribe()
    document.removeEventListener('visibilitychange', onVisibility)
  }
}
