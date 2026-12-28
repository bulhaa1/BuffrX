// The editor inside BuffrX's own window, in and out of full screen: node editor-fullscreen.mjs <port> <monitor width> <monitor height>
// Looks at every frame the page draws: the picture must fit its stage in each of them, the full screen shape may only be seen at
// the full screen size, and the page is covered while the window moves. Prints "FULLSCREEN PASS" when all of it held.
const [port, wide, high] = process.argv.slice(2).map(Number)
const sleep = (ms) => new Promise((done) => setTimeout(done, ms))
let bad = 0
const ok = (good, what, detail = '') => {
  if (!good) bad++
  console.log(good ? 'ok  ' : 'FAIL', what, detail)
}
let target
for (let i = 0; i < 80 && !target; i++) {
  try {
    target = (await (await fetch(`http://127.0.0.1:${port}/json`)).json()).find((t) => t.type === 'page')
  } catch {}
  if (!target) await sleep(250)
}
if (!target) {
  console.log('FAIL the editor window never opened')
  process.exit(1)
}
const socket = new WebSocket(target.webSocketDebuggerUrl)
await new Promise((open) => (socket.onopen = open))
let lastId = 0
const waiting = new Map()
socket.onmessage = (message) => {
  const data = JSON.parse(message.data)
  if (data.id) waiting.get(data.id)?.(data)
}
const send = (method, params = {}) =>
  new Promise((done) => {
    waiting.set(++lastId, done)
    socket.send(JSON.stringify({ id: lastId, method, params }))
  })
const page = async (expression) => (await send('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true })).result?.result?.value
await send('Emulation.setFocusEmulationEnabled', { enabled: true })
let ready = false
for (let i = 0; i < 100 && !ready; i++, await sleep(100)) ready = await page(`document.querySelector('video')?.readyState >= 2`)
ok(ready, 'the clip is in the editor')
await sleep(1000)

// After a frame's layout, and after whatever answers to it: what that frame shows.
await page(`(() => {
  window.__frames = []
  const look = () => {
    const stage = document.querySelector('.area-stage'), video = document.querySelector('[data-slot] video')
    const room = video.closest('.inset-2').getBoundingClientRect(), picture = video.getBoundingClientRect()
    const cover = document.querySelector('.bx-cover')
    window.__frames.push({ covered: cover ? +getComputedStyle(cover).opacity : 0, t: Math.round(performance.now()), w: innerWidth, h: innerHeight, full: 'full' in stage.dataset,
      room: [Math.round(room.width), Math.round(room.height)], picture: [Math.round(picture.width), Math.round(picture.height)],
      off: Math.round(Math.max(room.left - picture.left, room.top - picture.top, picture.right - room.right, picture.bottom - room.bottom)),
      slack: Math.round(Math.min(room.width - picture.width, room.height - picture.height)) })
  }
  const channel = new MessageChannel()
  channel.port1.onmessage = look
  const frame = () => { channel.port2.postMessage(0); requestAnimationFrame(frame) }
  requestAnimationFrame(frame)
})()`)
let start = await page('[innerWidth, innerHeight]')
const turn = async (name, full, size) => {
  await page('void (window.__frames.length = 0)')
  for (const type of ['rawKeyDown', 'keyUp']) await send('Input.dispatchKeyEvent', { type, key: name === 'in' ? 'f' : 'Escape', code: name === 'in' ? 'KeyF' : 'Escape', windowsVirtualKeyCode: name === 'in' ? 70 : 27 })
  await sleep(1200)
  const frames = await page('window.__frames')
  const last = frames.at(-1)
  const shape = (f) => JSON.stringify({ ...f, t: 0, covered: 0 })
  const seenFrames = frames.filter((f) => f.covered < 1)
  const shapes = seenFrames.filter((f, i) => !i || shape(f) !== shape(seenFrames[i - 1]))
  const moved = frames.findIndex((f, i) => i && f.w !== frames[i - 1].w)
  const seen = shapes.map((f) => `${f.t - frames[0].t}ms ${f.w}x${f.h}${f.full ? ' full' : ''} picture ${f.picture} in ${f.room}`).join(' | ')
  ok(last.full === full && last.w === size[0] && last.h === size[1], `${name}: ends at ${size}`, `${last.w}x${last.h} full ${last.full}`)
  const wrong = seenFrames.filter((f) => f.off > 1 || f.slack > 2)
  ok(!wrong.length, `${name}: the picture fits in every frame that is seen`, `${wrong.length} of ${seenFrames.length} wrong`)
  // The window shows its old picture for a frame or two at its new size, which no page can see: it is covered on both sides of the move.
  ok(moved < 0 ? start[0] === wide && start[1] === high : [-2, -1, 0, 1].every((i) => frames[moved + i]?.covered === 1), `${name}: covered while the window moves`, moved < 0 ? 'it did not move' : frames.slice(Math.max(moved - 8, 0), moved + 10).map((f) => f.covered.toFixed(1)).join(' '))
  const dark = frames.filter((f) => f.covered === 1)
  ok(dark.length && dark.at(-1).t - dark[0].t < 250, `${name}: dark for a moment only`, `${dark.length ? dark.at(-1).t - dark[0].t : 'never'} ms`)
  ok(!last.covered, `${name}: the cover is gone`)
  ok(shapes.length === 2, `${name}: one change, not several`, seen)
}
for (let round = 0; round < 3; round++) {
  await turn('in', true, [wide, high])
  await turn('out', false, start)
}
// An expanded editor fills the work area: full screen must give that size back, and the button must still restore the small one.
const small = start
const expand = async () => (await page(`window.__TAURI_INTERNALS__.invoke('parent_expand')`), await sleep(800), await page('[innerWidth, innerHeight]'))
start = await expand()
ok(start[0] === wide && start[1] > small[1], 'expanded fills the work area', start)
await turn('in', true, [wide, high])
await turn('out', false, start)
const back = await expand()
ok(String(back) === String(small), 'the small size comes back', `${back} was ${small}`)
console.log(bad ? `FULLSCREEN FAIL ${bad}` : 'FULLSCREEN PASS')
process.exit(bad ? 1 : 0)
