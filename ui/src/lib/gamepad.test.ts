import assert from 'node:assert/strict'
import test from 'node:test'
import { buttonEdges, editorHints, enginePads, PAD, scrubDeltaSeconds, stickAxis, timelineHints, watchGamepads, type GamepadFrame } from './gamepad.ts'

test('stickAxis applies deadzone and smooth quadratic curve', () => {
  assert.equal(stickAxis(0), 0)
  assert.equal(stickAxis(0.21), 0)
  assert.equal(stickAxis(-0.22), 0)
  assert.ok(Math.abs(stickAxis(1) - 1) < 1e-5)
  assert.ok(Math.abs(stickAxis(-1) + 1) < 1e-5)
  const mid = stickAxis(0.61)
  assert.ok(mid > 0.2 && mid < 0.3)
})

test('scrubDeltaSeconds combines fast left-stick and fine right-stick motion', () => {
  assert.equal(scrubDeltaSeconds(0, 0, 0.016), 0)
  assert.ok(Math.abs(scrubDeltaSeconds(1, 0, 0.5, 10, 2) - 5) < 1e-5)
  assert.ok(Math.abs(scrubDeltaSeconds(0, -1, 0.5, 10, 2) + 1) < 1e-5)
  assert.equal(scrubDeltaSeconds(1, 1, 0, 10, 2), 0)
})

test('buttonEdges detects rising and falling controller edges', () => {
  const prev = [false, true, false, false]
  const next = [true, false, false, true]
  const edges = buttonEdges(prev, next)
  assert.deepEqual(edges.pressed, [PAD.A, PAD.Y])
  assert.deepEqual(edges.released, [PAD.B])
})

test('triggers stay grabbed through small fluctuations and release with no stick movement', (t) => {
  let tick: FrameRequestCallback
  const pad = {
    connected: true, axes: [0, 0, 0, 0],
    buttons: Array.from({ length: 16 }, () => ({ pressed: false, value: 0 })),
  }
  const globals = {
    window: Object.assign(new EventTarget(), { setTimeout: () => 1, clearTimeout: () => {} }),
    document: Object.assign(new EventTarget(), { visibilityState: 'visible' }),
    navigator: { getGamepads: () => [pad] },
    requestAnimationFrame: (callback: FrameRequestCallback) => { tick = callback; return 1 },
    cancelAnimationFrame: () => {},
  }
  for (const [name, value] of Object.entries(globals)) {
    const previous = Object.getOwnPropertyDescriptor(globalThis, name)
    Object.defineProperty(globalThis, name, { value, configurable: true })
    t.after(() => {
      if (previous) Object.defineProperty(globalThis, name, previous)
      else Reflect.deleteProperty(globalThis, name)
    })
  }
  const frames: GamepadFrame[] = []
  const stop = watchGamepads(() => {}, frame => frames.push(frame))
  tick!(10)
  pad.buttons[PAD.LT].value = 0.5
  tick!(20)
  pad.buttons[PAD.LT].value = 0.3
  tick!(30)
  pad.buttons[PAD.LT].value = 0
  tick!(40)
  tick!(50)
  assert.deepEqual(frames.map(f => [f.pressed, f.released]), [[[PAD.LT], []], [[], [PAD.LT]]])
  pad.axes[0] = 0.8
  tick!(60)
  pad.axes[0] = 0
  tick!(70)
  tick!(80)
  assert.deepEqual(frames.slice(2).map(f => f.lx), [0.8, 0])
  stop()
})

test('on Linux the engine is the pad: no browser API is touched, and only a focused page asks for it', (t) => {
  let tick: FrameRequestCallback = () => {}
  let focused = false
  const listened: string[] = []
  const page = Object.assign(new EventTarget(), { setTimeout: () => 1, clearTimeout: () => {}, setInterval: () => 1, clearInterval: () => {} })
  const listen = page.addEventListener.bind(page)
  page.addEventListener = (type: string, ...rest: [EventListener]) => { listened.push(type); listen(type, ...rest) }
  const globals = {
    window: page,
    document: Object.assign(new EventTarget(), { visibilityState: 'visible', hasFocus: () => focused }),
    navigator: { getGamepads: () => { throw new Error('this hangs WebKitGTK') } },
    requestAnimationFrame: (callback: FrameRequestCallback) => { tick = callback; return 1 },
    cancelAnimationFrame: () => { tick = () => {} },
  }
  for (const [name, value] of Object.entries(globals)) {
    const previous = Object.getOwnPropertyDescriptor(globalThis, name)
    Object.defineProperty(globalThis, name, { value, configurable: true })
    t.after(() => {
      if (previous) Object.defineProperty(globalThis, name, previous)
      else Reflect.deleteProperty(globalThis, name)
    })
  }
  const asked: boolean[] = [], here: boolean[] = [], frames: GamepadFrame[] = []
  const source = enginePads(on => asked.push(on))
  const stop = watchGamepads(on => here.push(on), frame => frames.push(frame), source)
  assert.deepEqual(asked, [])
  focused = true
  page.dispatchEvent(new Event('focus'))
  assert.deepEqual(asked, [true])
  const rest = { pads: 1, buttons: 0, lt: 0, rt: 0, lx: 0, ly: 0, rx: 0, ry: 0 }
  source.feed(rest)
  tick(10)
  source.feed({ ...rest, buttons: 1 << PAD.B, ly: 1 })
  tick(20)
  assert.deepEqual(frames.map(f => [f.pressed, f.ly]), [[[PAD.B], -1]])
  source.feed({ ...rest, pads: 0 })
  assert.deepEqual(here, [false, true, false])
  focused = false
  page.dispatchEvent(new Event('blur'))
  assert.deepEqual(asked, [true, false])
  stop()
  assert.ok(!listened.some(type => type.startsWith('gamepad')))
})

test('engine pad frames: the first button press leaves the page answering and the playhead moving', (t) => {
  let tick: FrameRequestCallback = () => {}
  let scheduled = 0
  const page = Object.assign(new EventTarget(), { setTimeout: () => 1, clearTimeout: () => {}, setInterval: () => 1, clearInterval: () => {} })
  const globals = {
    window: page,
    document: Object.assign(new EventTarget(), { visibilityState: 'visible', hasFocus: () => true }),
    navigator: { getGamepads: () => { throw new Error('this hangs WebKitGTK') } },
    requestAnimationFrame: (callback: FrameRequestCallback) => { tick = callback; scheduled += 1; return scheduled },
    cancelAnimationFrame: () => {},
  }
  for (const [name, value] of Object.entries(globals)) {
    const previous = Object.getOwnPropertyDescriptor(globalThis, name)
    Object.defineProperty(globalThis, name, { value, configurable: true })
    t.after(() => {
      if (previous) Object.defineProperty(globalThis, name, previous)
      else Reflect.deleteProperty(globalThis, name)
    })
  }
  const watched: boolean[] = []
  const source = enginePads(on => watched.push(on))
  let connected = false
  let playhead = 0
  const frames: GamepadFrame[] = []
  const stop = watchGamepads(on => { connected = on }, frame => {
    frames.push(frame)
    playhead += scrubDeltaSeconds(frame.lx, frame.rx, frame.dtSec, 18, 2.5)
  }, source)
  const rest = { pads: 1, buttons: 0, lt: 0, rt: 0, lx: 0, ly: 0, rx: 0, ry: 0 }
  source.feed(rest)
  assert.deepEqual(watched, [true])
  assert.equal(connected, true)
  tick(1)
  const beforePress = scheduled
  source.feed({ ...rest, buttons: 1 << PAD.A })
  tick(17)
  assert.ok(frames.some(frame => frame.pressed.includes(PAD.A)), 'the first press reaches the page')
  assert.ok(scheduled > beforePress, 'the page asks for its next frame after the first press')
  source.feed(rest)
  tick(33)
  assert.ok(frames.some(frame => frame.released.includes(PAD.A)), 'the release reaches the page too')
  source.feed({ ...rest, lx: 1 })
  tick(49)
  assert.ok(frames.some(frame => frame.lx === 1))
  assert.ok(playhead > 0.01, 'the playhead moves after the first press')
  assert.ok(scheduled > beforePress + 2, 'the animation loop still answers after the press')
  stop()
})

test('editorHints and timelineHints return expected keyboard and controller hints', () => {
  const edKey = editorHints()
  assert.ok(edKey.some((h) => h.key === 'space' && h.verb === 'play'))
  assert.ok(edKey.some((h) => h.key === '?' && h.verb === 'shortcuts'))

  const tlPad = timelineHints(true, false)
  const tlPadClip = timelineHints(true, true)
  assert.ok(tlPad.some((h) => h.key === 'x' && h.verb === 'clip'))
  assert.ok(tlPadClip.some((h) => h.key === 'x' && h.verb === 'save clip'))

  const tlKey = timelineHints(false, false)
  const tlKeyClip = timelineHints(false, true)
  assert.ok(tlKey.some((h) => h.key === 'c' && h.verb === 'clip'))
  assert.ok(tlKeyClip.some((h) => h.key === 'enter' && h.verb === 'save'))
})

test('trim hints match the active device and show how to move and undo a held edge', () => {
  for (const pad of [false, true]) {
    const clip = timelineHints(pad, true)
    assert.ok(clip.some(h => h.key === (pad ? 'LT' : '1') && h.verb === 'hold start'))
    assert.ok(clip.some(h => h.key === (pad ? 'RT' : '2') && h.verb === 'hold end'))
    const moving = timelineHints(pad, true, true)
    assert.ok(moving.some(h => h.verb === 'frame'))
    assert.ok(moving.some(h => h.key === (pad ? 'B' : 'esc') && h.verb === 'undo trim'))
    assert.ok(!moving.some(h => h.verb.includes('save')))
  }
})

test('the footer groups physical keys and reserves emphasis for the current clip action', () => {
  const seek = timelineHints(false, false).find(h => h.verb === 'seek')
  assert.deepEqual(seek?.key, ['←', '→'])
  const jump = timelineHints(false, true, true).find(h => h.verb === '10 sec')
  assert.deepEqual(jump, { modifier: 'shift', key: ['←', '→'], verb: '10 sec' })
  for (const pad of [false, true]) {
    for (const clipping of [false, true]) {
      const hints = timelineHints(pad, clipping)
      assert.deepEqual(hints.filter(h => h.kind === 'primary').map(h => h.key), [pad ? 'x' : clipping ? 'enter' : 'c'])
      assert.deepEqual(hints.filter(h => h.kind === 'transport').map(h => h.key), [pad ? 'a' : 'space'])
    }
    assert.ok(!timelineHints(pad, true, true).some(h => h.kind === 'primary'))
  }
})
