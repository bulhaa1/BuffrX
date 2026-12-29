// Drives the running Timeline page over WebView2 DevTools: node timeline.mjs <port> [folder for pictures of failures]
// Two stretches of footage with a gap are on the bar. Prints one line per check, a METRICS line with what it timed,
// and "TIMELINE PASS" when every check held. A second run with the place the first one printed checks that reopening goes back.
// The rule behind most checks: a settled seek ends on a picture.

const [port, shots, place] = process.argv.slice(2)
import { writeFileSync } from 'node:fs'
const sleep = (ms) => new Promise((done) => setTimeout(done, ms))
let bad = 0
const metrics = {}
const ok = (good, what, detail = '') => {
  if (!good) bad++
  console.log(good ? 'ok  ' : 'FAIL', what, detail)
}

let target
for (let i = 0; i < 80 && !target; i++) {
  try {
    target = (await (await fetch(`http://127.0.0.1:${port}/json`)).json()).find((t) => t.type === 'page' && /timeline/i.test(t.url))
  } catch {}
  if (!target) await sleep(250)
}
if (!target) {
  console.log('FAIL the Timeline window never opened')
  process.exit(1)
}
const socket = new WebSocket(target.webSocketDebuggerUrl)
await new Promise((open) => (socket.onopen = open))
let lastId = 0
const waiting = new Map()
const pageErrors = []
let gone = false
socket.onclose = () => {
  gone = true
  for (const done of waiting.values()) done({})
}
socket.onmessage = (message) => {
  const data = JSON.parse(message.data)
  if (data.id) {
    waiting.get(data.id)?.(data)
    waiting.delete(data.id)
  } else if (data.method === 'Runtime.exceptionThrown') pageErrors.push(data.params.exceptionDetails.exception?.description?.slice(0, 200) ?? data.params.exceptionDetails.text)
}
const send = (method, params = {}) =>
  new Promise((done) => {
    if (gone) return done({})
    waiting.set(++lastId, done)
    socket.send(JSON.stringify({ id: lastId, method, params }))
  })
const page = async (expression) => {
  const reply = await send('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true })
  if (reply.result?.exceptionDetails) throw new Error(reply.result.exceptionDetails.exception?.description ?? 'page error')
  return reply.result?.result?.value
}
await send('Runtime.enable')
// The window is a covered strip that never has the focus: the page must still count as focused.
await send('Emulation.setFocusEmulationEnabled', { enabled: true })

const keys = {
  Space: [' ', 'Space', 32], Minus: ['-', 'Minus', 189], Zero: ['0', 'Digit0', 48], Clip: ['c', 'KeyC', 67], In: ['i', 'KeyI', 73], Left: ['ArrowLeft', 'ArrowLeft', 37], Right: ['ArrowRight', 'ArrowRight', 39],
  Home: ['Home', 'Home', 36], End: ['End', 'End', 35], Escape: ['Escape', 'Escape', 27], CapsM: ['M', 'KeyM', 77],
}
const down = (name, shift = false, autoRepeat = false) => {
  const [key, code, vk] = keys[name]
  return send('Input.dispatchKeyEvent', { type: 'rawKeyDown', key, code, windowsVirtualKeyCode: vk, modifiers: shift ? 8 : 0, autoRepeat })
}
const up = (name, shift = false) => {
  const [key, code, vk] = keys[name]
  return send('Input.dispatchKeyEvent', { type: 'keyUp', key, code, windowsVirtualKeyCode: vk, modifiers: shift ? 8 : 0 })
}
const press = async (name, shift) => {
  await down(name, shift)
  await up(name, shift)
}
const mouse = (x, y, type, extra = {}) => send('Input.dispatchMouseEvent', { type, x, y, button: 'left', clickCount: 1, ...extra })
const box = (id) => page(`(()=>{const r=document.getElementById(${JSON.stringify(id)}).getBoundingClientRect();return{x:r.x,y:r.y,w:r.width,h:r.height}})()`)
const click = async (x, y) => {
  await mouse(x, y, 'mouseMoved', { button: 'none' })
  await mouse(x, y, 'mousePressed')
  await mouse(x, y, 'mouseReleased')
}
const clickId = async (id) => {
  const b = await box(id)
  await click(b.x + b.w / 2, b.y + b.h / 2)
}

const loaded = async () => {
  for (let i = 0; i < 80; i++) {
    if (await page(`(()=>{const v=document.getElementById('v');return !!v&&v.readyState>=2&&!v.seeking})()`)) return true
    await sleep(250)
  }
  return false
}
if (!(await loaded())) {
  console.log('FAIL the page opened on no picture', await page(`(()=>{const v=document.getElementById('v');return JSON.stringify({ready:v.readyState,src:!!v.src,error:v.error&&v.error.message,seeking:v.seeking,visibility:document.visibilityState,body:document.body.className,span:document.getElementById('span').textContent,fail:document.getElementById('fail').className+' '+document.getElementById('failtext').textContent,empty:!document.getElementById('empty').hidden,bar:document.getElementById('bar').getAttribute('aria-valuemax')})})()`))
  process.exit(1)
}
// A throttled page draws nothing and would read as blank pictures: that is an invalid run, not a result.
// A busy PC can starve the first second while other cases run, so it gets ten to reach the same rate.
const frames = `new Promise(done=>{let n=0;const f=()=>{n++;requestAnimationFrame(f)};requestAnimationFrame(f);setTimeout(()=>done({n,state:document.visibilityState}),1000)})`
let awake = await page(frames)
for (let i = 1; i < 10 && (awake.state !== 'visible' || awake.n < 20); i++) awake = await page(frames)
if (awake.state !== 'visible' || awake.n < 20) {
  console.log('FAIL invalid run, the page is throttled', JSON.stringify(awake))
  process.exit(1)
}
console.log('page', await page(`[...document.scripts].map(s=>s.src.split('/').pop()).filter(Boolean).join(' ')`))

if (place && place !== 'live') {
  // Long enough for the page to have gone on to Live, which is what used to throw the place away.
  await sleep(5000)
  const at = Number(await page(`document.getElementById('bar').getAttribute('aria-valuenow')`))
  ok(Math.abs(at - Number(place)) < 1500, 'reopening goes back to the moment being reviewed', `closed at ${place}, opened at ${at}`)
  // Screen share on for longer than two turns of the copy of the screen behind the page, then off. cases.py watches the window.
  const behind = () => page(`getComputedStyle(document.getElementById('backdrop')).backgroundImage`)
  const pressed = () => page(`document.getElementById('sharescreen').getAttribute('aria-pressed')`)
  ok((await pressed()) === 'false', 'every opening starts hidden from a screen share')
  await clickId('sharescreen')
  await sleep(1000)
  const [on, copy] = [await pressed(), await behind()]
  await sleep(7000)
  ok(on === 'true' && copy.startsWith('url(') && copy === (await behind()), 'the page takes no copy of the screen while a screen share can see it', `pressed ${on}, copy of ${copy.length}`)
  await clickId('sharescreen')
  await sleep(4500)
  ok((await pressed()) === 'false' && !pageErrors.length, 'the button hides it again', pageErrors.slice(0, 3).join(' | '))
  console.log(bad ? `TIMELINE FAIL ${bad}` : 'TIMELINE PASS')
  process.exit(0)
}

// What the page is asked for and when its picture answers: t0 at the input, frame at the first new video frame.
await page(`(()=>{const v=document.getElementById('v');const t=window.__t={t0:0,frame:0,loads:0};
  const mark=e=>{if(!e.repeat){t.t0=performance.now();t.frame=0}};addEventListener('keydown',mark,true);addEventListener('pointerdown',mark,true);
  const tick=now=>{if(t.t0&&!t.frame&&now>t.t0)t.frame=now;v.requestVideoFrameCallback(tick)};v.requestVideoFrameCallback(tick);
  v.addEventListener('loadstart',()=>t.loads++)})()`)
const state = () =>
  page(`(()=>{const v=document.getElementById('v'),t=window.__t,q=v.getVideoPlaybackQuality(),shown=id=>!document.getElementById(id).hidden;
  return{ms:t.frame?t.frame-t.t0:null,loads:t.loads,ready:v.readyState,seeking:v.seeking,hold:shown('hold'),still:shown('still'),empty:shown('empty'),
  fail:document.getElementById('fail').classList.contains('on'),paused:v.paused,time:v.currentTime,at:Number(document.getElementById('bar').getAttribute('aria-valuenow')),
  muted:document.getElementById('mute').getAttribute('aria-pressed')==='true',dropped:q.droppedVideoFrames,frames:q.totalVideoFrames}})()`)
// Close well behind the newest footage: the next run of this file must find itself there.
const closeInReview = async () => {
  await press('Home')
  await sleep(1500)
  console.log('PLACE', (await state()).at)
  await clickId('volume')
  await sleep(200)
  await press('Escape')
  for (let i = 0; i < 20 && !gone; i++) await sleep(150)
  ok(gone, 'Esc closes the Timeline after the volume slider was used')
}

// The hold canvas over a picture that is ready is that same picture, so it does not count.
const blank = (s) => s.ready < 2 || s.seeking || s.still || s.empty || s.fail
if (place === 'live') {
  // The writer is still running: go Live, step back inside what Live holds, and play on into the published footage.
  const liveNow = async () => {
    await clickId('live')
    await sleep(9000)
  }
  await liveNow()
  const edge = await state()
  ok(!blank(edge) && !edge.paused, 'Live plays', JSON.stringify(edge))
  for (let i = 0; i < 3; i++) {
    await press('Left')
    await sleep(120)
  }
  await sleep(700)
  const back = await state()
  const moved = (edge.at - back.at) / 1000
  ok(!blank(back), 'a step back from Live ends on a picture', JSON.stringify(back))
  ok(moved > 1 && moved < 5, 'three steps back from Live move about three seconds', `${moved} s`)
  ok(back.loads === edge.loads, 'a step back from Live reads nothing again', `${back.loads - edge.loads} reloads`)
  ok(!back.paused, 'playback goes on after stepping back from Live')
  await sleep(12000)
  const on = await state()
  ok(!blank(on) && on.at - back.at > 8000, 'playing on from there continues into the published footage', `${(on.at - back.at) / 1000} s in 12 s, paused ${on.paused}`)
  // One step is the hard case: what is held runs out before the writer's chunk is published. Tried at three points in a chunk.
  for (const wait of [0, 2000, 4000]) {
    await liveNow()
    await sleep(wait)
    const at = (await state()).at
    await press('Left')
    await sleep(11000)
    const later = await state()
    ok(!later.paused && !blank(later) && later.at - at > 4000, `playback goes on after one step back from Live (${wait} ms in)`, `${(later.at - at) / 1000} s, paused ${later.paused}`)
  }
  // The newest published second, played while the writer goes on: the end of what is there is a wait, not the end.
  // The picture is playing, so it plays on from there. A press here would pause the wait.
  if ((await state()).paused) await press('Space')
  await press('End')
  await sleep(1500)
  const tail = await state()
  await sleep(16000)
  const grew = await state()
  ok(grew.at - tail.at > 4000, 'playing the newest second waits for the next piece and goes on', `${(grew.at - tail.at) / 1000} s in 16 s, paused ${grew.paused}`)
  // Paused there while the next piece lands, then played again.
  await press('End')
  await sleep(1500)
  const caught = await state()
  await press('Space')
  await sleep(7000)
  const rested = await state()
  ok(rested.paused && Math.abs(rested.at - caught.at) < 300, 'Space pauses at the newest second', `${(rested.at - caught.at) / 1000} s, paused ${rested.paused}`)
  await press('Space')
  await sleep(9000)
  const again = await state()
  ok(again.at - rested.at > 3000 && again.at - rested.at < 10000, 'Space plays on from there', `${(again.at - rested.at) / 1000} s in 9 s, paused ${again.paused}`)
  await liveNow()
  await press('In')
  await sleep(800)
  const marked = await state()
  await sleep(1500)
  ok(marked.paused && (await state()).time === marked.time, 'marking a clip start in Live holds the frame')
  await press('Escape')
  await sleep(300)
  await closeInReview()
  ok(!pageErrors.length, 'no page errors', pageErrors.slice(0, 3).join(' | '))
  console.log(bad ? `TIMELINE FAIL ${bad}` : 'TIMELINE PASS')
  process.exit(0)
}

// What a missing picture looked like: the first few of each kind, with a screenshot.
const seen = {}
const why = async (kind, s) => {
  seen[kind] = (seen[kind] ?? 0) + 1
  if (seen[kind] > 3) return
  const flags = ['seeking', 'hold', 'still', 'empty', 'fail'].filter((name) => s[name])
  console.log('     miss', kind, JSON.stringify({ flags, ready: s.ready, at: s.at, time: Math.round(s.time * 1000), visible: await page(`document.visibilityState`),
    ranges: await page(`(()=>{const b=document.getElementById('v').buffered;return Array.from({length:b.length},(_,i)=>[Math.round(b.start(i)*1000),Math.round(b.end(i)*1000)])})()`) }))
  if (shots && seen[kind] === 1) {
    const shot = (await send('Page.captureScreenshot', {})).result?.data
    if (shot) writeFileSync(`${shots}/${kind}.png`, Buffer.from(shot, 'base64'))
  }
}
const spread = (name, values) => {
  const sorted = values.filter((v) => v !== null).sort((a, b) => a - b)
  const at = (part) => (sorted.length ? Math.round(sorted[Math.min(sorted.length - 1, Math.floor(sorted.length * part))]) : null)
  metrics[name] = { n: values.length, timed: sorted.length, median: at(0.5), p95: at(0.95), worst: at(1) }
}
const paused = async () => {
  await page(`document.activeElement?.blur()`)
  if (!(await state()).paused) await press('Space')
  await sleep(200)
}

for (let i = 0; i < 6 && !/all/i.test(await page(`document.getElementById('zoomwin').textContent`)); i++) {
  await clickId('zoomwin')
  await sleep(250)
}
await paused()

// One-second steps from the start, across the gap.
await press('Home')
await sleep(1200)
const steps = []
let stepBlank = 0
const before = (await state()).loads
for (let i = 0; i < 30; i++) {
  await press('Right', false)
  await sleep(600)
  const s = await state()
  steps.push(s.ms)
  if (blank(s)) {
    stepBlank++
    await why('step', s)
  }
}
spread('stepRightMs', steps)
metrics.stepRight = { blank: stepBlank, rebuilds: (await state()).loads - before }
ok(!stepBlank, 'every one-second step ends on a picture', `${stepBlank} of 30 did not`)

// Clicks across the whole bar, both ends and the gap included.
await paused()
const bar = await box('bar')
const clicks = []
const misses = []
const clickLoads = (await state()).loads
for (let i = 0; i < 40; i++) {
  const part = [0.001, 0.999, 0.5, 0.25, 0.75][i % 5] + (i % 5 < 2 ? 0 : (Math.floor(i / 5) - 4) * 0.025)
  await click(bar.x + bar.w * part, bar.y + bar.h / 2)
  await sleep(700)
  const s = await state()
  clicks.push(s.ms)
  if (blank(s)) {
    misses.push(part.toFixed(3))
    await why('click', s)
  }
}
spread('clickMs', clicks)
metrics.click = { blank: misses.length, rebuilds: (await state()).loads - clickLoads }
ok(!misses.length, 'every click on the bar ends on a picture', misses.length ? `blank at ${misses.join(' ')}` : '')

// The right end, asked for again and again.
await paused()
await press('End')
await sleep(1200)
const endLoads = (await state()).loads
let endBlank = 0
for (let i = 0; i < 6; i++) {
  await press('Right', true)
  await sleep(1500)
  const s = await state()
  if (blank(s)) {
    endBlank++
    await why('end', s)
  }
}
metrics.end = { blank: endBlank, rebuilds: (await state()).loads - endLoads }
ok(!endBlank, 'a seek past the end still shows a picture', `${endBlank} of 6 did not`)

// A held arrow.
await press('Home')
await sleep(1500)
await page(`document.activeElement?.blur()`)
const held = await state()
await down('Right')
for (let i = 0; i < 40; i++) {
  await sleep(33)
  await down('Right', false, true)
}
await up('Right')
await sleep(1500)
const after = await state()
metrics.held = { rebuilds: after.loads - held.loads, movedSeconds: (after.at - held.at) / 1000, blank: blank(after) }
ok(!blank(after), 'a held arrow ends on a picture')
ok(after.loads - held.loads <= 2, 'a held arrow does not rebuild on every repeat', `${after.loads - held.loads} rebuilds`)

// A drag from the start to far past what is loaded.
await press('Home')
await sleep(1500)
const from = await state()
await mouse(bar.x + bar.w * 0.02, bar.y + bar.h / 2, 'mouseMoved', { button: 'none' })
await mouse(bar.x + bar.w * 0.02, bar.y + bar.h / 2, 'mousePressed')
for (let i = 1; i <= 30; i++) {
  await mouse(bar.x + bar.w * (0.02 + (0.93 * i) / 30), bar.y + bar.h / 2, 'mouseMoved', { buttons: 1 })
  await sleep(16)
}
await sleep(1200)
const holding = await state()
await mouse(bar.x + bar.w * 0.95, bar.y + bar.h / 2, 'mouseReleased')
await sleep(1500)
const dropped = await state()
// While the button is down the picture must either have moved there (a rebuild) or be the still for that moment.
metrics.drag = { rebuilds: holding.loads - from.loads, still: holding.still, blankAfter: blank(dropped) }
ok(holding.still || holding.loads > from.loads, 'a far drag shows the moment under the pointer while held', JSON.stringify(metrics.drag))
ok(!blank(dropped), 'a far drag ends on a picture')

// Playback.
await press('Home')
await sleep(1500)
const start = await state()
await press('Space')
await sleep(15000)
const end = await state()
await press('Space')
metrics.playback = { seconds: 15, movedSeconds: (end.at - start.at) / 1000, frames: end.frames - start.frames, dropped: end.dropped - start.dropped }
ok(end.at - start.at > 10000, 'playback keeps moving', `${(end.at - start.at) / 1000} s in 15 s`)

// A clip that ends with the footage plays on repeat.
await press('End')
await sleep(1500)
await press('In')  // makes the default 30 seconds ...
await sleep(500)
await press('In')  // ... which now start at the playhead, a second before the end
await sleep(500)
const loopFrom = (await state()).at
await clickId('previewclip')
await sleep(20000)  // many laps: a status poll in the instant before the start of a lap once stopped it
const looped = await state()
ok(!looped.paused && Math.abs(looped.at - loopFrom) < 2500, 'a clip at the newest footage repeats', `from ${loopFrom}, at ${looped.at}, paused ${looped.paused}`)
await press('Escape')
await press('Home')  // the next check plays, and there is only a second left here
await sleep(1500)

// The volume slider must not take the keys with it.
await paused()
await clickId('volume')
await sleep(200)
const quiet = await state()
await press('Space')
await sleep(500)
ok((await state()).paused !== quiet.paused, 'Space still plays after the volume slider was used')
await paused()

// Caps Lock: the M key sends "M" with no Shift. That is a marker, not mute.
const muted = (await state()).muted
await press('CapsM')
await sleep(500)
ok((await state()).muted === muted, 'Caps Lock does not turn the marker key into mute')

// A right click removes the marker at once, and Ctrl+Z puts it back.
const marks = () => page(`document.querySelectorAll('#markers .mk').length`)
const made = await marks()
const pin = await page(`(()=>{const r=[...document.querySelectorAll('#markers .mk')].find(e=>e.offsetParent)?.getBoundingClientRect();return r&&{x:r.x+r.width/2,y:r.y+r.height/2}})()`)
if (pin) {
  await mouse(pin.x, pin.y, 'mouseMoved', { button: 'none' })
  await mouse(pin.x, pin.y, 'mousePressed', { button: 'right' })
  await mouse(pin.x, pin.y, 'mouseReleased', { button: 'right' })
  await sleep(1000)
}
const removedTo = await marks()
for (const type of ['rawKeyDown', 'keyUp']) await send('Input.dispatchKeyEvent', { type, key: 'z', code: 'KeyZ', windowsVirtualKeyCode: 90, modifiers: 2 })
await sleep(1000)
ok(pin && removedTo === made - 1 && (await marks()) === made, 'Ctrl+Z puts a removed marker back', `${made} markers, ${removedTo} after the right click, ${await marks()} after Ctrl+Z`)

// What is drawn over the bar stays on the screen, and what a press leaves behind is true.
const rect = (selector) => page(`(()=>{const e=document.querySelector(${JSON.stringify(selector)});if(!e)return null;const r=e.getBoundingClientRect();return{x:r.x,y:r.y,w:r.width,h:r.height}})()`)
const pressOn = async (selector) => {
  const r = await rect(selector)
  if (r?.w) await click(r.x + r.w / 2, r.y + r.h / 2)
  await sleep(600)
  return Boolean(r?.w)
}
const screen = await page('innerWidth')
const strip = await box('bar')
for (const [end, x] of [['left', strip.x + 2], ['right', strip.x + strip.w - 2]]) {
  await mouse(x, strip.y + strip.h / 2, 'mouseMoved', { button: 'none' })
  await sleep(900)
  const hover = await box('bubble')
  ok(hover.w > 0 && hover.x >= 0 && hover.x + hover.w <= screen, `the hover picture stays on screen at the ${end} end`, JSON.stringify(hover))
}
await mouse(screen / 2, 10, 'mouseMoved', { button: 'none' })
for (let i = 0; i < 6; i++) await press('Minus')
await sleep(900)
const tags = await page(`[...document.querySelectorAll('#markers .mk:not(.bare)')].filter(p=>p.offsetParent).map(p=>{const s=getComputedStyle(p,'::before'),w=parseFloat(s.width)+parseFloat(s.paddingLeft)+parseFloat(s.paddingRight)+2,x=p.getBoundingClientRect().x+1;const from=p.classList.contains('edge-start')?x:p.classList.contains('edge-end')?x-w:x-w/2;return{from,to:from+w}})`)
ok(tags.length && tags.every((t) => t.from >= 0 && t.to <= screen), 'marker tags stay on screen', JSON.stringify(tags))
const zoomAt = (await box('zoom')).x
ok(await pressOn('#markers .mk:not(.bare)'), 'a marker can be picked')
ok((await box('zoom')).x === zoomAt, 'picking a marker moves no other control')
// C just after a hole clips the footage there, never the hole before it.
const hole = await page(`(()=>{const g=[...document.querySelectorAll('#gaps .gap')].find(e=>e.offsetParent);if(!g)return null;const r=g.getBoundingClientRect();return{to:r.right,from:g.dataset.fromMs}})()`)
if (hole) {
  await click(hole.to + 4, strip.y + strip.h * 0.3)
  await sleep(1500)
  await press('Clip')
  await sleep(1500)
  // Both measured now: opening the clip can move the view.
  const cut = await box('sel')
  const end = (await rect(`#gaps .gap[data-from-ms="${hole.from}"]`))
  ok(cut.w > 0 && end && Math.abs(cut.x - (end.x + end.w)) <= 6, 'a clip made just after a hole starts after it', `hole ends at ${end && end.x + end.w}, clip starts at ${cut.x}`)
  await press('Escape')
  await sleep(600)
} else ok(false, 'there is a hole on the bar to clip after')
await press('Zero')
// The "you jumped back" tag goes when the playhead jumps elsewhere.
await press('End')
await sleep(1500)
await press('Left')
await sleep(200)
const tagged = await page(`!document.getElementById('rewind-age').hidden`)
await press('End')
await sleep(200)
ok(tagged && (await page(`document.getElementById('rewind-age').hidden`)), 'a jump forward takes the old age tag down')
// An armed Delete is put away by any other press.
await clickId('viewclips')
await sleep(2500)
await pressOn('.tl-seg button:nth-child(2)')
await sleep(900)
await pressOn('.tl-shots button')
await sleep(900)
const armed = (await pressOn('[aria-label="Delete"]')) && Boolean(await rect('[aria-label="Press again to delete"]'))
await pressOn('[aria-label="Add to favorites"]')
ok(armed && !(await rect('[aria-label="Press again to delete"]')), 'another press disarms Delete')
await clickId('viewclips')
await sleep(1500)

ok(!pageErrors.length, 'no page errors', pageErrors.slice(0, 3).join(' | '))
console.log('METRICS', JSON.stringify(metrics))

await closeInReview()
console.log(bad ? `TIMELINE FAIL ${bad}` : 'TIMELINE PASS')
process.exit(0)
