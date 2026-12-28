// Drives the running clip editor over WebView2 DevTools: node editor.mjs <port> <clips folder>
// The clip is 10 s long. Prints one line per check and "EDITOR PASS" when all of them held.
import { readdirSync } from 'node:fs'

const [port, clips] = process.argv.slice(2)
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
const pageErrors = []
socket.onmessage = (message) => {
  const data = JSON.parse(message.data)
  if (data.id) waiting.get(data.id)?.(data)
  else if (data.method === 'Runtime.exceptionThrown') pageErrors.push(data.params.exceptionDetails.exception?.description?.slice(0, 200) ?? data.params.exceptionDetails.text)
  else if (data.method === 'Runtime.consoleAPICalled' && data.params.type === 'error') pageErrors.push(data.params.args.map((a) => a.value ?? a.description).join(' ').slice(0, 200))
}
const send = (method, params = {}) =>
  new Promise((done) => {
    waiting.set(++lastId, done)
    socket.send(JSON.stringify({ id: lastId, method, params }))
  })
const page = async (expression) => {
  const reply = await send('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true })
  if (reply.result?.exceptionDetails) throw new Error(reply.result.exceptionDetails.exception?.description ?? 'page error')
  return reply.result?.result?.value
}
const until = async (expression, ms, what) => {
  for (const limit = Date.now() + ms; Date.now() < limit; await sleep(100)) if (await page(expression).catch(() => false)) return true
  ok(false, what, 'timed out')
  return false
}
const key = async (name, code, vk, modifiers = 0) => {
  for (const type of ['rawKeyDown', 'keyUp']) await send('Input.dispatchKeyEvent', { type, key: name, code, windowsVirtualKeyCode: vk, modifiers })
  await sleep(150)
}
const mouse = (x, y, type, extra = {}) => send('Input.dispatchMouseEvent', { type, x, y, button: 'left', clickCount: 1, ...extra })
const press = async (x, y) => {
  await mouse(x, y, 'mouseMoved', { button: 'none' })
  await mouse(x, y, 'mousePressed')
  await mouse(x, y, 'mouseReleased')
  await sleep(300)
}
const click = async (label) => {
  const at = await page(`(()=>{const e=[...document.querySelectorAll('button,[role=button],[role=tab],[role=radio],[role=switch]')].find(e=>(e.getAttribute('aria-label')===${JSON.stringify(label)}||e.textContent.trim()===${JSON.stringify(label)})&&e.offsetParent);if(!e||e.disabled)return null;e.scrollIntoView({block:'nearest'});const r=e.getBoundingClientRect();return{x:r.x+r.width/2,y:r.y+r.height/2}})()`)
  if (at) await press(at.x, at.y)
  return Boolean(at)
}

const length = async () => {
  const label = await page(`document.querySelector('[role=timer]').getAttribute('aria-label')`)
  const [, minutes, seconds] = label.match(/of (\d+):(\d+)/) ?? []
  return Number(minutes) * 60 + Number(seconds)
}
const blocks = () => page(`[...document.querySelectorAll('.area-timeline [role=button]')].filter(e=>/^Clip \\d/.test(e.getAttribute('aria-label')||'')).map(e=>{const r=e.getBoundingClientRect();return{name:e.getAttribute('aria-label'),x:r.x,y:r.y,w:r.width,h:r.height}})`)
const layout = async () => (await blocks()).map((b) => `${b.name}@${Math.round(b.x)}+${Math.round(b.w)}`).join(' | ')
const select = async (index) => {
  const b = (await blocks())[index]
  await press(b.x + b.w / 2, b.y + b.h / 2)
}
const blur = () => page(`document.activeElement?.blur()`)
const right = async (times) => {
  for (let i = 0; i < times; i++) await key('ArrowRight', 'ArrowRight', 39)
}

// Somebody who clicks another window while this runs must not take the keys away from the page.
await send('Emulation.setFocusEmulationEnabled', { enabled: true })
if (!(await until(`[...document.querySelectorAll('video')].some(v=>v.readyState>=2)`, 25000, 'the clip loads'))) process.exit(1)
await sleep(1200)
await blur()
ok((await length()) === 10, 'opens a 10 s clip', await layout())

await key(' ', 'Space', 32)
await sleep(1500)
ok((await page(`Math.max(...[...document.querySelectorAll('video')].map(v=>v.currentTime))`)) > 0.8, 'plays')
await key(' ', 'Space', 32)

await key('Home', 'Home', 36, 2)
await right(3)
await key('c', 'KeyC', 67)
await sleep(300)
ok((await blocks()).length === 2, 'split makes two blocks', await layout())
if (bad) console.log('page:', await page(`JSON.stringify({timer:document.querySelector('[role=timer]')?.getAttribute('aria-label'),focus:document.activeElement?.outerHTML.slice(0,120),has:document.hasFocus(),hidden:document.hidden,inert:document.querySelectorAll('[inert]').length,video:[...document.querySelectorAll('video')].map(v=>[v.currentTime,v.paused,v.seeking,v.readyState])})`))
await right(2)
await key('c', 'KeyC', 67)
await sleep(300)
ok((await blocks()).length === 3, 'a second split')
await key('z', 'KeyZ', 90, 2)
ok((await blocks()).length === 2, 'undo')
await key('y', 'KeyY', 89, 2)
ok((await blocks()).length === 3, 'redo')

const drag = async (dx) => {
  const b = (await blocks())[0]
  const x = b.x + b.w * 0.8
  const y = b.y + b.h / 2
  await mouse(x, y, 'mouseMoved', { button: 'none' })
  await mouse(x, y, 'mousePressed')
  for (let i = 1; i <= 8; i++) {
    await mouse(x + (dx * i) / 8, y, 'mouseMoved', { buttons: 1 })
    await sleep(30)
  }
  await mouse(x + dx, y, 'mouseReleased')
  await sleep(400)
}
const before = await layout()
await drag(12)
ok((await layout()) === before, 'a nudge moves nothing', await layout())
await drag(330)
ok((await layout()) !== before, 'a drag moves the block', await layout())
await key('z', 'KeyZ', 90, 2)
ok((await layout()) === before, 'undo puts it back')

await blur()
await key('Home', 'Home', 36, 2)
await select(1)
await key('Delete', 'Delete', 46)
await sleep(400)
await click('All')
ok((await length()) === 8, 'delete removes 2 s', await length())
ok(await click('2×'), 'speed 2x')
await sleep(400)
ok((await length()) === 4, 'the length halves', await length())
ok(await click('1:1'), 'crop 1:1')

const slider = async (name, steps) => {
  const found = await page(`(()=>{const e=[...document.querySelectorAll('input[type=range]')].find(e=>{const g=e.closest('[role=group]');return((g?.textContent||'')+(g?.getAttribute('aria-label')||'')).includes(${JSON.stringify(name)})});e?.focus();return Boolean(e)})()`)
  if (found) await right(steps)
  return found
}
await click('Color')
ok(await slider('Exposure', 8), 'exposure slider')
await click('Effects')
ok(await slider('Smooth motion', 5), 'smooth motion slider')

const saved = () => readdirSync(clips, { recursive: true }).filter((f) => f.endsWith('.mp4') && !/tmp|part/.test(f)).length
const save = async (what) => {
  const had = saved()
  await blur()
  await key('s', 'KeyS', 83, 2)
  for (let i = 0; i < 400 && saved() === had; i++) await sleep(100)
  await until(`!/exporting|saving|cancel/i.test(document.querySelector('.area-inspector,[role=tabpanel]')?.innerText||'')`, 40000, what)
  await sleep(700)
  ok(saved() > had && !(await page(`/export failed/i.test(document.body.innerText)`)), what, `${had} to ${saved()} files`)
}
await save('export one clip')
await select(0)
await key('ArrowRight', 'ArrowRight', 39, 1)
await sleep(500)
ok(/Clip 1: .*Clip 2: /.test(await layout()), 'Alt+Right reorders', await layout())
await save('export a join')
ok(pageErrors.length === 0, 'no page errors', pageErrors.join(' | '))
console.log(bad ? `EDITOR FAIL ${bad}` : 'EDITOR PASS')
process.exit(bad ? 1 : 0)
