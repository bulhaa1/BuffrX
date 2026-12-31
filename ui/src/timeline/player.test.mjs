import assert from 'node:assert/strict'
import { test } from 'node:test'

// Small fragmented MP4 with one video track; the player still runs the production MP4 parser.
const bytes = (...parts) => Uint8Array.from(parts.flatMap((part) => [...part]))
const u32 = (n) => Uint8Array.of(n >>> 24, n >>> 16, n >>> 8, n)
const str = (s) => Uint8Array.from([...s].map((c) => c.charCodeAt(0)))
const box = (type, ...body) => { const data = bytes(...body); return bytes(u32(data.length + 8), str(type), data) }
const full = (type, flags, ...body) => box(type, u32(flags), ...body)
const videoEntry = box('avc1', new Uint8Array(78), box('avcC', Uint8Array.of(1, 100, 0, 31)))
const tkhd = full('tkhd', 0, u32(0), u32(0), u32(1))
const mdhd = full('mdhd', 0, u32(0), u32(0), u32(1000))
const hdlr = full('hdlr', 0, u32(0), str('vide'))
const stsd = full('stsd', 0, u32(1), videoEntry)
const moov = box('moov', box('trak', tkhd, box('mdia', mdhd, hdlr, box('minf', box('stbl', stsd)))))
const init = bytes(box('ftyp', str('isom')), moov)
const fragment = (time) => bytes(
  box('moof', full('mfhd', 0, u32(0)), box('traf', full('tfhd', 0x20008, u32(1), u32(500)),
    full('tfdt', 0, u32(time)), full('trun', 0, u32(1)))),
  box('mdat', Uint8Array.of(1, 2, 3)),
)

class FakeBuffer extends EventTarget {
  end = 0
  appended = 0
  refuse = false
  stall = false
  quota = false
  inits = 0
  changed = []
  static quotaAll = false
  changeType(mime) { this.changed.push(mime) }
  get buffered() { return { length: this.end ? 1 : 0, start: () => 0, end: () => this.end } }
  appendBuffer(data) {
    const type = String.fromCharCode(...new Uint8Array(data).subarray(4, 8))
    if ((this.quota || FakeBuffer.quotaAll) && type === 'moof') throw new DOMException('quota', 'QuotaExceededError')
    if (this.refuse && type === 'moof') {
      queueMicrotask(() => this.dispatchEvent(new Event('error')))
      return
    }
    if (type === 'ftyp' || type === 'moov') this.inits++
    if (media?.buffer === this && media.readyState === 'ended') media.readyState = 'open'
    if (type === 'moof') {
      this.appended++
      this.end += 0.5
    }
    if (this.stall) return
    queueMicrotask(() => this.dispatchEvent(new Event('updateend')))
  }
}
let media
class FakeMedia extends EventTarget {
  static isTypeSupported() { return true }
  constructor() { super(); media = this; this.buffer = new FakeBuffer(); this.readyState = 'open'; this.ended = 0 }
  endOfStream() { this.readyState = 'ended'; this.ended++ }
  addSourceBuffer() { return this.buffer }
}
class FakeVideo extends EventTarget {
  paused = true
  currentTime = 0
  duration = Infinity
  currentSrc = ''
  readyState = 0
  videoWidth = 1920
  videoHeight = 1080
  set src(value) {
    this.currentSrc = value
    this.readyState = 4
    queueMicrotask(() => media.dispatchEvent(new Event('sourceopen')))
  }
  play() { this.paused = false; return Promise.resolve() }
  pause() { this.paused = true }
  removeAttribute() {}
  load() { this.currentSrc = ''; this.readyState = 0 }
}

test('audio-only replay reports a codec failure and ignores old events during a replacement seek', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let source = 0
  globalThis.fetch = async () => new Response(bytes(init, fragment(0)))
  URL.createObjectURL = () => `blob:test-${++source}`
  URL.revokeObjectURL = () => {}
  const states = []
  const video = new FakeVideo()
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video, { onState: (state, detail) => states.push({ state, detail }) })
  const markLoaded = () => video.dispatchEvent(new Event('loadeddata'))
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 2500, chunks: [
    { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 },
    { file: 'second', startMs: 2000, endMs: 2500, published: true, epoch: 0 },
  ] }
  try {
    await player.load(session, 0)
    const stale = video.currentSrc
    video.videoWidth = video.videoHeight = 0
    await video.play()
    markLoaded()
    assert.equal(states.at(-1).state, 'codec')
    assert.match(states.at(-1).detail, /can still be saved/)
    assert.equal(video.paused, true)
    assert.equal(player.seekPreview(0), false)
    markLoaded()
    assert.equal(states.filter(({ state }) => state === 'codec').length, 1)

    await player.seek(2000)
    const current = video.currentSrc
    video.currentSrc = stale
    markLoaded()
    assert.equal(states.at(-1).state, 'buffering', 'a previous source cannot fail this seek')
    video.currentSrc = current
    video.readyState = 0
    markLoaded()
    assert.equal(states.at(-1).state, 'buffering', 'a reset element has no loaded frame to classify')
    video.readyState = 4
    video.videoWidth = 1920
    video.videoHeight = 1080
    markLoaded()
    assert.equal(states.at(-1).state, 'ready')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('audio-only live footage reports a codec failure instead of playing', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const file = bytes(init, fragment(0), fragment(500), fragment(1000), fragment(1500), fragment(2000))
  globalThis.fetch = async () => new Response(file)
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const states = []
  const video = new FakeVideo()
  video.videoWidth = video.videoHeight = 0
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video, { onState: (state) => states.push(state) })
  try {
    player.updateSession({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 0, chunks: [] })
    await player.startLive()
    await player.live('first', 0, file.length)
    assert.deepEqual(states, ['buffering', 'codec'])
    assert.equal(video.paused, true)
    assert.equal(player.isLive(), false)
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('Live follows the edge: normal speed near it, faster behind it, a jump when far behind', async () => {
  globalThis.window ??= {}
  const { liveCatchUp } = await import('./player.ts')
  assert.deepEqual(liveCatchUp(1.5, 1), { rate: 1 })
  assert.deepEqual(liveCatchUp(3.5, 1), { rate: 1 }, 'not yet behind enough to speed up')
  assert.equal(liveCatchUp(4.2, 1).rate, 1.08)
  assert.equal(liveCatchUp(4.2, 1).jumpTo, undefined)
  assert.equal(liveCatchUp(3.5, 1.08).rate, 1.08, 'keeps catching up until 3 s behind')
  assert.equal(liveCatchUp(2.9, 1.08).rate, 1, 'back to normal speed at 3 s')
  assert.equal(liveCatchUp(11, 1).rate, 1)
  assert.equal(liveCatchUp(11, 1).jumpTo, 3)
})

test('Live appends each fragment once, follows chunk rotation, and restarts after pause', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let file = bytes(init, fragment(0))
  const files = new Map([['first', file]])
  globalThis.fetch = async (address) => {
    const url = new URL(address)
    const data = files.get(decodeURIComponent(url.pathname.slice(1)))
    const from = Number(url.searchParams.get('piece'))
    if (from >= data.length) return new Response(null, { status: 416 })
    return new Response(data.subarray(from), {
      status: 206, headers: { 'Content-Range': `bytes ${from}-${data.length - 1}/${data.length}` },
    })
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  try {
    const { TimelinePlayer } = await import('./player.ts')
    const video = new FakeVideo()
    const player = new TimelinePlayer(video)
    const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 0, chunks: [] }
    await player.load(session, 0)
    await player.startLive()
    await player.live('first', 0, file.length)
    assert.equal(media.buffer.appended, 1)
    assert.equal(video.paused, true, 'wait for enough fragments to absorb delivery jitter')
    file = bytes(file, fragment(500))
    files.set('first', file)
    await player.live('first', 0, file.length)
    assert.equal(media.buffer.appended, 2)
    video.currentTime = 0
    file = bytes(file, fragment(1000), fragment(1500), fragment(2000))
    files.set('first', file)
    await player.live('first', 0, file.length)
    assert.equal(video.currentTime, 0, 'initial playback starts further behind the edge than one fragment')
    assert.equal(video.paused, false, 'playback starts once buffered')
    await player.live('first', 0, file.length)
    assert.equal(media.buffer.appended, 5)
    assert.equal(video.currentTime, 0, 'new fragments never seek the playhead')
    assert.equal(player.liveBytes.length, init.length, 'only the init is held once every fragment is appended')
    file = bytes(init, fragment(0))
    files.set('second', file)
    await player.live('second', 2500, file.length)
    assert.equal(media.buffer.appended, 6)
    player.stopLive()
    video.pause()
    file = bytes(file, fragment(500))
    files.set('second', file)
    await player.live('second', 2500, file.length)
    assert.equal(media.buffer.appended, 6)
    assert.equal(video.paused, true)
    await player.startLive()
    await player.live('second', 2500, file.length)
    assert.equal(media.buffer.appended, 7, 'returning to Live keeps the buffered stream')
    assert.equal(video.paused, false, 'returning to Live resumes immediately from buffered footage')
    assert.equal(video.currentTime, 0.5, 'returning to Live jumps to the latest buffered edge')
    player.stopLive()
    video.pause()
    await player.startLive()
    file = bytes(file, fragment(1000))
    files.set('second', file)
    let resolveFetch
    globalThis.fetch = () => new Promise((resolve) => { resolveFetch = resolve })
    const pending = player.live('second', 2500, file.length)
    while (!resolveFetch) await new Promise((resolve) => setImmediate(resolve))
    player.stopLive()
    video.pause()
    resolveFetch(new Response(file, { status: 200 }))
    await pending
    assert.equal(video.paused, true, 'a late fragment cannot undo a pause')
    player.close()
  } finally {
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a new seek interrupts a slow earlier load instead of waiting for it', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let started
  const fetching = new Promise((resolve) => { started = resolve })
  let release
  globalThis.fetch = (address, options) => {
    if (decodeURIComponent(new URL(address).pathname).includes('slow')) {
      started()
      return new Promise((resolve, reject) => {
        release = () => resolve(new Response(bytes(init, fragment(0))))
        options.signal.addEventListener('abort', () => reject(new DOMException('Aborted', 'AbortError')), { once: true })
      })
    }
    return Promise.resolve(new Response(bytes(init, fragment(0))))
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(new FakeVideo())
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 2500, chunks: [
    { file: 'slow', startMs: 0, endMs: 500, published: true, epoch: 0 },
    { file: 'fast', startMs: 2000, endMs: 2500, published: true, epoch: 0 },
  ] }
  try {
    const old = player.load(session, 0)
    await fetching
    const latest = player.seek(2000)
    const result = await Promise.race([latest.then(() => 'done'), new Promise((resolve) => setTimeout(() => resolve('blocked'), 100))])
    assert.equal(result, 'done', 'the latest seek must not wait for an obsolete fetch')
    assert.equal(player.positionMs(), 2000)
    await old
  } finally {
    release?.()
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a seek can replace an append whose buffer never answers', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const first = bytes(init, fragment(0))
  const second = bytes(init, fragment(500))
  const files = new Map([['first', first], ['second', second]])
  globalThis.fetch = async (address) => {
    const url = new URL(address)
    const data = files.get(decodeURIComponent(url.pathname.slice(1)))
    return new Response(data, { status: 200 })
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  try {
    const { TimelinePlayer } = await import('./player.ts')
    const player = new TimelinePlayer(new FakeVideo())
    const chunk = (file, startMs) => ({ file, startMs, endMs: startMs + 500, published: true, epoch: 0 })
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 500, chunks: [chunk('first', 0)] }, 0)
    // The buffer takes the next segment and never sends updateend: the append is parked.
    media.buffer.stall = true
    const appending = player.append([chunk('first', 0), chunk('second', 500)])
    await new Promise((resolve) => setImmediate(resolve))
    const seek = player.seek(1000)
    const result = await Promise.race([seek.then(() => 'done'), new Promise((resolve) => setTimeout(() => resolve('blocked'), 100))])
    assert.equal(result, 'done', 'the seek must not wait for a stale append forever')
    await appending
  } finally {
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})


test('a clip larger than the media buffer fails instead of rebuilding for ever', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const file = bytes(init, fragment(0))
  globalThis.fetch = async () => new Response(file, { status: 200 })
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  try {
    const { TimelinePlayer } = await import('./player.ts')
    const states = []
    const player = new TimelinePlayer(new FakeVideo(), { onState: (state) => states.push(state) })
    FakeBuffer.quotaAll = true
    const chunks = [
      { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 },
      { file: 'second', startMs: 500, endMs: 1000, published: true, epoch: 0 },
    ]
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 1000, chunks }, 0)
    assert.equal(states.at(-1), 'error', 'the page is told the footage is too large')
  } finally {
    FakeBuffer.quotaAll = false
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})


test('switching sessions aborts old media and opens only the new session', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let started
  const fetching = new Promise((resolve) => { started = resolve })
  const requests = []
  globalThis.fetch = (address, options) => {
    const path = decodeURIComponent(new URL(address).pathname)
    requests.push(path)
    if (path.includes('old')) {
      started()
      return new Promise((_resolve, reject) => options.signal.addEventListener('abort', () => reject(new DOMException('Aborted', 'AbortError')), { once: true }))
    }
    return Promise.resolve(new Response(bytes(init, fragment(0))))
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(new FakeVideo())
  const make = (id, file) => ({ id, title: id, availableStartMs: 0, availableEndMs: 500, chunks: [{ file, startMs: 0, endMs: 500, published: true, epoch: 0 }] })
  try {
    const previous = player.load(make('old', 'old'), 0)
    await fetching
    const current = player.load(make('new', 'new'), 0)
    await current
    await previous
    assert.equal(player.positionMs(), 0)
    assert.ok(requests.some((path) => path.includes('new')))
    assert.equal(player.loaded().endMs, 500)
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a seek within buffered footage does not wait for later chunks', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let started
  const fetching = new Promise((resolve) => { started = resolve })
  let release
  globalThis.fetch = (address) => {
    if (decodeURIComponent(new URL(address).pathname).includes('slow')) {
      started()
      return new Promise((resolve) => { release = () => resolve(new Response(bytes(init, fragment(0)))) })
    }
    return Promise.resolve(new Response(bytes(init, fragment(0))))
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  const player = new TimelinePlayer(video)
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 1000, chunks: [
    { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 },
    { file: 'slow', startMs: 500, endMs: 1000, published: true, epoch: 0 },
  ] }
  try {
    const load = player.load(session, 0)
    await fetching
    assert.equal(player.loaded().endMs, 500, 'a chunk is not advertised as loaded while its fetch is pending')
    const seek = player.seek(250)
    const result = await Promise.race([seek.then(() => 'done'), new Promise((resolve) => setTimeout(() => resolve('blocked'), 100))])
    assert.equal(result, 'done', 'already buffered footage must be seekable immediately')
    assert.equal(video.currentTime, 0.25)
    release()
    await load
  } finally {
    release?.()
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a failed chunk append does not mark missing footage as loaded', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let missing = true
  globalThis.fetch = (address) => Promise.resolve(
    decodeURIComponent(new URL(address).pathname).includes('next') && missing
      ? new Response(null, { status: 404 })
      : new Response(bytes(init, fragment(0))),
  )
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(new FakeVideo())
  const first = { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 }
  const next = { file: 'next', startMs: 500, endMs: 1000, published: true, epoch: 0 }
  try {
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 500, chunks: [first] }, 0)
    await player.append([first, next])
    assert.equal(player.loaded().endMs, 500, 'missing media cannot extend the playable window')
    missing = false
    await player.append([first, next])
    assert.equal(player.loaded().endMs, 1000, 'the chunk can be retried when it becomes available')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a playing seek resumes as soon as the new window is ready', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  globalThis.fetch = () => Promise.resolve(new Response(bytes(init, fragment(0))))
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  const player = new TimelinePlayer(video)
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 2500, chunks: [
    { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 },
    { file: 'next', startMs: 2000, endMs: 2500, published: true, epoch: 0 },
  ] }
  try {
    await player.load(session, 0)
    await video.play()
    await player.seek(2000, () => true)
    assert.equal(video.paused, false, 'a rebuild must not turn a playing seek into a pause')
    await player.seek(0, () => false)
    assert.equal(video.paused, true, 'a user pause during the rebuild must not be undone')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('two seeks in a row rebuild the window once', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  globalThis.fetch = () => Promise.resolve(new Response(bytes(init, fragment(0))))
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  const logs = []
  const player = new TimelinePlayer(video, { onLog: (message) => logs.push(message) })
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 12500, chunks: [
    { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 },
    { file: 'early', startMs: 8000, endMs: 8500, published: true, epoch: 0 },
    { file: 'late', startMs: 12000, endMs: 12500, published: true, epoch: 0 },
  ] }
  try {
    await player.load(session, 0)
    const opens = () => logs.filter((message) => message.startsWith('open:')).length
    assert.equal(opens(), 1, 'the load opens one window')
    // A wheel settles on a target, then the reader adds a notch to it: only the newest target rebuilds.
    await Promise.all([player.seek(8000), player.seek(12000)])
    assert.equal(opens(), 2, 'a seek that a newer seek replaced never opens a window of its own')
    assert.equal(player.loaded().startMs, 12000, 'the window is the one the newest seek asked for')
    assert.equal(player.positionMs(), 12000)
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('an append started as a seek begins never reports the seek as a failure', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  globalThis.fetch = () => Promise.resolve(new Response(bytes(init, fragment(0))))
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  const states = []
  const player = new TimelinePlayer(video, { onState: (state) => states.push(state) })
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 12500, chunks: [
    { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 },
    { file: 'early', startMs: 8000, endMs: 8500, published: true, epoch: 0 },
    { file: 'late', startMs: 12000, endMs: 12500, published: true, epoch: 0 },
  ] }
  try {
    await player.load(session, 0)
    const seeking = player.seek(12000)
    const appending = player.append(session.chunks)
    await Promise.all([seeking, appending])
    assert.ok(!states.includes('append-failed'), 'the seek abort is not a failed append')
    assert.ok(!states.includes('error'), 'the picture was not dropped')
    assert.equal(player.appendFailed, false)
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a seek asked for during a seek never paints the moment it replaced', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let started
  const fetching = new Promise((resolve) => { started = resolve })
  let release
  globalThis.fetch = (address, options) => {
    if (decodeURIComponent(new URL(address).pathname).includes('slow')) {
      started()
      return new Promise((resolve, reject) => {
        release = () => resolve(new Response(bytes(init, fragment(0))))
        options.signal.addEventListener('abort', () => reject(new DOMException('Aborted', 'AbortError')), { once: true })
      })
    }
    return Promise.resolve(new Response(bytes(init, fragment(0))))
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  let player
  // Every move of the picture, as a session moment: what the page paints its needle from.
  const painted = []
  let raw = 0
  Object.defineProperty(video, 'currentTime', {
    get: () => raw,
    set: (value) => {
      raw = value
      painted.push((player.loaded()?.startMs ?? 0) + value * 1000)
    },
  })
  player = new TimelinePlayer(video)
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 12500, chunks: [
    { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 },
    { file: 'slow', startMs: 8000, endMs: 8500, published: true, epoch: 0 },
    { file: 'late', startMs: 12000, endMs: 12500, published: true, epoch: 0 },
  ] }
  try {
    await player.load(session, 0)
    const replaced = player.seek(8000)
    await fetching
    const asked = painted.length
    const newest = player.seek(12000)
    release()
    await Promise.all([replaced, newest])
    assert.equal(player.positionMs(), 12000, 'the picture lands on the moment last asked for')
    const after = painted.slice(asked)
    assert.ok(after.length > 0, 'the newer seek moved the picture')
    assert.ok(after.every((at) => at >= 11999), `no paint of the replaced moment, saw ${after.join(', ')}`)
  } finally {
    release?.()
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('scrub previews avoid busy decoders and never seek into evicted footage', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  globalThis.fetch = () => Promise.resolve(new Response(bytes(init, fragment(0))))
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  let fastSeeks = 0
  video.fastSeek = () => { fastSeeks++ }
  const player = new TimelinePlayer(video)
  const chunk = { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 }
  try {
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 500, chunks: [chunk] }, 0)
    video.seeking = true
    assert.equal(player.seekPreview(250, true), true)
    assert.equal(fastSeeks, 0, 'do not queue a second preview seek while decoding')
    video.seeking = false
    assert.equal(player.seekPreview(250, true), true)
    assert.equal(fastSeeks, 1)
    player.evictedToMs = 300
    assert.equal(player.seekPreview(250, true), false, 'an evicted target needs a rebuild')
    assert.equal(fastSeeks, 1)
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a rejected append is reported once, timeupdate does not retry it, and a growth append does', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let offline = true
  const asked = []
  globalThis.fetch = (address) => {
    const name = decodeURIComponent(new URL(address).pathname).slice(1)
    asked.push(name)
    if (name === 'next' && offline) return Promise.reject(new Error('offline'))
    return Promise.resolve(new Response(bytes(init, fragment(0))))
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  const states = []
  const player = new TimelinePlayer(video, { onState: (state, detail) => states.push([state, detail]) })
  const failed = () => states.filter(([state]) => state === 'append-failed')
  const first = { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 }
  const next = { file: 'next', startMs: 500, endMs: 1000, published: true, epoch: 0 }
  try {
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 500, chunks: [first] }, 0)
    await player.append([first, next])
    assert.equal(failed().length, 1, 'one failure episode is one report')
    assert.match(failed()[0][1], /offline/, 'the card says what failed')
    assert.equal(
      states.filter(([state]) => state === 'error' || state === 'missing').length,
      0,
      'a failed chunk is a soft problem, not a dead preview',
    )
    assert.equal(player.appendFailed, true)
    assert.match(player.appendError, /offline/, 'the last error is kept for the page')
    assert.equal(player.loaded().endMs, 500, 'footage that failed is not marked loaded')
    // A second call in the same episode fails again but is not a new episode.
    await player.append([first, next])
    assert.equal(failed().length, 1, 'the same episode is not reported again')
    // A growth append does try the file again: it may have become readable since.
    const askedBefore = asked.length
    await player.append([first, next])
    assert.equal(asked.length, askedBefore + 2, 'a growth append retries the failed chunk, and a failed read is tried twice')
    assert.equal(failed().length, 1, 'the retry in the same episode is not reported again')
    // The tick asks four times a second; it must not ask again while the failure stands.
    const before = asked.length
    video.paused = false
    video.dispatchEvent(new Event('timeupdate'))
    await new Promise((resolve) => setImmediate(resolve))
    assert.equal(failed().length, 1, 'timeupdate reported the same failure again')
    assert.equal(asked.length, before, 'timeupdate fetched again while failed')
    // A growth append that works clears the flag and the message.
    offline = false
    await player.append([first, next])
    assert.equal(player.appendFailed, false)
    assert.equal(player.appendError, '')
    assert.equal(player.loaded().endMs, 1000, 'the recovered append extends the window')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a Live switch cancels an append in flight without calling it a failure', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let requested
  const fetching = new Promise((resolve) => { requested = resolve })
  const file = bytes(init, fragment(0))
  globalThis.fetch = (address, options) => {
    if (decodeURIComponent(new URL(address).pathname).includes('slow')) {
      requested()
      return new Promise((resolve, reject) => {
        options.signal.addEventListener('abort', () => reject(new DOMException('Aborted', 'AbortError')), { once: true })
      })
    }
    return Promise.resolve(new Response(file))
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  const states = []
  const player = new TimelinePlayer(video, { onState: (state, detail) => states.push([state, detail]) })
  const first = { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 }
  const slow = { file: 'slow', startMs: 500, endMs: 1000, published: true, epoch: 0 }
  try {
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 1000, chunks: [first] }, 0)
    await player.startLive()
    await player.live('first', 0, file.length)
    player.stopLive()
    video.pause()
    const appending = player.append([first, slow])
    await fetching
    await player.startLive()
    await appending
    assert.deepEqual(states.filter(([state]) => state === 'append-failed'), [], 'an intentional abort is not a read failure')
    assert.equal(player.appendFailed, false)
    assert.equal(player.appendError, '')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('an append the media buffer refuses resolves and is reported once', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  globalThis.fetch = () => Promise.resolve(new Response(bytes(init, fragment(0))))
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  const states = []
  const rejections = []
  const onRejection = (reason) => rejections.push(reason)
  process.on('unhandledRejection', onRejection)
  const player = new TimelinePlayer(video, { onState: (state, detail) => states.push([state, detail]) })
  const first = { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 }
  const next = { file: 'next', startMs: 500, endMs: 1000, published: true, epoch: 0 }
  try {
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 500, chunks: [first] }, 0)
    // The one rebuild out of a dead buffer is already spent: this is what a second refusal does.
    player.recoveredAt = performance.now()
    media.buffer.refuse = true
    await player.append([first, next])
    await new Promise((resolve) => setImmediate(resolve))
    assert.deepEqual(rejections, [], 'a refused append leaves no unhandled rejection')
    assert.equal(states.filter(([state]) => state === 'append-failed').length, 1)
    assert.equal(player.appendFailed, true)
    assert.match(player.appendError, /refused/)
    assert.equal(player.loaded().endMs, 500, 'a refused segment does not extend the window')
  } finally {
    process.off('unhandledRejection', onRejection)
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a chunk written on new encoder headers gets its own init segment, and a new codec changes type first', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const initWith = (entry) => bytes(box('ftyp', str('isom')),
    box('moov', box('trak', tkhd, box('mdia', mdhd, hdlr, box('minf', box('stbl', full('stsd', 0, u32(1), entry)))))))
  // Same codec string, other parameter sets (an effort step), then another profile (a codec the browser must switch to).
  const swapped = initWith(box('avc1', new Uint8Array(78), box('avcC', Uint8Array.of(1, 100, 0, 31, 9))))
  const recoded = initWith(box('avc1', new Uint8Array(78), box('avcC', Uint8Array.of(1, 77, 0, 31))))
  const files = new Map([
    ['a', bytes(init, fragment(0))], ['b', bytes(init, fragment(0))],
    ['c', bytes(swapped, fragment(0))], ['d', bytes(recoded, fragment(0))],
  ])
  globalThis.fetch = async (address) => new Response(files.get(decodeURIComponent(new URL(address).pathname.slice(1))), { status: 200 })
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  try {
    const { TimelinePlayer } = await import('./player.ts')
    const states = []
    const player = new TimelinePlayer(new FakeVideo(), { onState: (state) => states.push(state) })
    const chunks = ['a', 'b', 'c', 'd'].map((file, i) => ({ file, startMs: i * 500, endMs: (i + 1) * 500, published: true, epoch: 0 }))
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 2000, chunks }, 0)
    assert.equal(media.buffer.appended, 4, 'every chunk is appended')
    assert.equal(media.buffer.inits, 3, 'the first chunk, then each chunk whose headers changed, and no repeat for an identical one')
    assert.deepEqual(media.buffer.changed, ['video/mp4; codecs="avc1.4D001F, mp4a.40.2"'], 'a new codec switches the buffer before its init')
    assert.ok(!states.includes('error') && !states.includes('codec'))
    player.close()
  } finally {
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

const tick = () => new Promise((resolve) => setImmediate(resolve))
const until = async (condition, tries = 100) => {
  for (let i = 0; i < tries && !condition(); i++) await tick()
  assert.ok(condition(), 'the expected player step happened')
}

test('a rejected codec makes SDR preview copies one finalized chunk at a time', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const oldSupported = FakeMedia.isTypeSupported
  let allowed = false
  FakeMedia.isTypeSupported = () => allowed
  const requested = []
  globalThis.fetch = async (address) => {
    requested.push(decodeURIComponent(new URL(address).pathname))
    return new Response(bytes(init, fragment(0)))
  }
  let blobs = 0
  URL.createObjectURL = () => `blob:preview-${++blobs}`
  URL.revokeObjectURL = () => {}
  const states = []
  const fallbackStates = []
  const calls = []
  const video = new FakeVideo()
  const chunks = [
    { file: 'first-hdr', startMs: 0, endMs: 5000, published: true, epoch: 0 },
    { file: 'second-hdr', startMs: 5000, endMs: 10000, published: true, epoch: 0 },
  ]
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 10000, chunks }
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video, {
    onState: (state, detail) => states.push([state, detail]),
    onFallback: (status) => fallbackStates.push(status),
    fallback: async (chunk, signal, onProgress) => {
      calls.push({ file: chunk.file, signal })
      assert.equal(signal.aborted, false)
      onProgress?.(0.5)
      allowed = true
      return `C:\\cache\\proxy-${chunk.file}.mp4`
    },
  })
  try {
    await player.load(session, 0)
    assert.equal(calls.length, 1, 'opening a fallback window converts only the current chunk')
    assert.ok(requested.at(-1).includes('proxy-first-hdr'), 'the proxy file feeds the player')
    assert.equal(requested.filter((path) => path === '/first-hdr').length, 1,
      'the rejected source is fetched once to identify its codec, never appended after conversion')
    assert.equal(player.loaded().endMs, 5000)
    assert.ok(fallbackStates.some((status) => status.active && status.converting))
    video.videoWidth = 1920
    video.videoHeight = 1080
    video.dispatchEvent(new Event('loadeddata'))
    assert.equal(states.at(-1)[0], 'ready')
    assert.equal(fallbackStates.at(-1).active, true)
    assert.equal(fallbackStates.at(-1).converting, false)
    assert.ok(!states.some(([state]) => state === 'codec' || state === 'error'))

    await player.append(chunks)
    assert.equal(calls.length, 2, 'one append converts at most the next chunk')
    assert.ok(requested.at(-1).includes('proxy-second-hdr'))
    assert.equal(player.loaded().endMs, 10000)
    assert.ok(!states.some(([state]) => state === 'codec' || state === 'error'))
  } finally {
    player.close()
    FakeMedia.isTypeSupported = oldSupported
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a codec that loads audio only falls back to an SDR preview copy', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const oldSupported = FakeMedia.isTypeSupported
  FakeMedia.isTypeSupported = () => true
  const requested = []
  globalThis.fetch = async (address) => {
    requested.push(decodeURIComponent(new URL(address).pathname))
    return new Response(bytes(init, fragment(0)))
  }
  let blobs = 0
  URL.createObjectURL = () => `blob:audio-${++blobs}`
  URL.revokeObjectURL = () => {}
  const states = []
  const fallbackStates = []
  let fallbackCalls = 0
  const video = new FakeVideo()
  const session = {
    id: 's',
    title: 's',
    availableStartMs: 0,
    availableEndMs: 5000,
    chunks: [{ file: 'picture', startMs: 0, endMs: 5000, published: true, epoch: 0 }],
  }
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video, {
    onState: (state, detail) => states.push([state, detail]),
    onFallback: (status) => fallbackStates.push(status),
    fallback: async (chunk, signal, onProgress) => {
      fallbackCalls++
      assert.equal(signal.aborted, false)
      onProgress?.(0.25)
      return `C:\\cache\\proxy-${chunk.file}.mp4`
    },
  })
  try {
    await player.load(session, 0)
    await video.play()
    assert.equal(fallbackCalls, 0, 'native support is tried first')
    video.videoWidth = 0
    video.videoHeight = 0
    video.dispatchEvent(new Event('loadeddata'))
    await until(() => fallbackCalls === 1 && fallbackStates.at(-1)?.converting === false)
    await new Promise((resolve) => setImmediate(resolve))
    assert.ok(requested.at(-1).includes('proxy-picture'), 'the fallback file replaced the audio-only source')
    video.videoWidth = 1920
    video.videoHeight = 1080
    video.dispatchEvent(new Event('loadeddata'))
    assert.equal(states.at(-1)[0], 'ready')
    assert.equal(fallbackStates.at(-1).active, true)
    assert.equal(video.paused, false, 'a playing audio-only source resumes as the SDR picture')
    assert.ok(!states.some(([state]) => state === 'codec' || state === 'error'))
  } finally {
    player.close()
    FakeMedia.isTypeSupported = oldSupported
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a failed SDR preview copy reports an error and close cancels pending work', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const oldSupported = FakeMedia.isTypeSupported
  FakeMedia.isTypeSupported = () => false
  globalThis.fetch = async () => new Response(bytes(init, fragment(0)))
  URL.createObjectURL = () => 'blob:preview'
  URL.revokeObjectURL = () => {}
  const states = []
  const fallbackStates = []
  const signals = []
  const video = new FakeVideo()
  const session = {
    id: 's',
    title: 's',
    availableStartMs: 0,
    availableEndMs: 5000,
    chunks: [{ file: 'broken', startMs: 0, endMs: 5000, published: true, epoch: 0 }],
  }
  const { TimelinePlayer } = await import('./player.ts')
  let rejectNext = true
  let allow = false
  const player = new TimelinePlayer(video, {
    onState: (state, detail) => states.push([state, detail]),
    onFallback: (status) => fallbackStates.push(status),
    fallback: (chunk, signal) => {
      signals.push(signal)
      if (rejectNext) return Promise.reject(new Error('encoder unavailable'))
      allow = true
      return new Promise((resolve) => {
        void resolve
        void chunk
      })
    },
  })
  try {
    await player.load(session, 0)
    assert.equal(states.at(-1)[0], 'error')
    assert.match(states.at(-1)[1], /preview copy could not be made.*encoder unavailable/)
    assert.equal(fallbackStates.at(-1).active, false)

    // A second attempt is cancelled by close while conversion is pending.
    rejectNext = false
    const pending = player.load(session, 0)
    await until(() => signals.length >= 2)
    const last = signals.at(-1)
    assert.equal(last.aborted, false)
    player.close()
    assert.equal(last.aborted, true, 'closing the preview cancels its pending SDR conversion')
    await Promise.race([pending.then(() => 'done'), new Promise((resolve) => setTimeout(() => resolve('blocked'), 100))]).then(
      (result) => assert.equal(result, 'done', 'closing does not wait for an abandoned conversion'),
    )
    assert.ok(!states.slice(-1).some(([state, detail]) => state === 'error' && /cancelled/.test(detail ?? '')))
    assert.equal(allow, true)
  } finally {
    player.close()
    FakeMedia.isTypeSupported = oldSupported
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a seek aborts an older SDR conversion and ignores its late result', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const oldSupported = FakeMedia.isTypeSupported
  let allow = false
  FakeMedia.isTypeSupported = () => allow
  const requested = []
  globalThis.fetch = async (address) => {
    requested.push(decodeURIComponent(new URL(address).pathname))
    return new Response(bytes(init, fragment(0)))
  }
  URL.createObjectURL = () => 'blob:preview'
  URL.revokeObjectURL = () => {}
  const signals = []
  let releaseOld
  const old = new Promise((resolve) => { releaseOld = resolve })
  const video = new FakeVideo()
  const session = {
    id: 's',
    title: 's',
    availableStartMs: 0,
    availableEndMs: 11000,
    chunks: [
      { file: 'first', startMs: 0, endMs: 5000, published: true, epoch: 0 },
      { file: 'second', startMs: 6000, endMs: 11000, published: true, epoch: 0 },
    ],
  }
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video, {
    fallback: (chunk, signal) => {
      signals.push({ chunk: chunk.file, signal })
      if (signals.length === 1) return old
      allow = true
      return Promise.resolve(`C:\\cache\\proxy-${chunk.file}.mp4`)
    },
  })
  try {
    const loading = player.load(session, 0)
    await until(() => signals.length === 1)
    const seeking = player.seek(6000)
    assert.equal(signals[0].signal.aborted, true, 'the replaced seek aborted the first conversion')
    releaseOld('C:\\cache\\proxy-first.mp4')
    await Promise.all([loading, seeking])
    assert.equal(signals.length, 2)
    assert.equal(signals[1].signal.aborted, false)
    assert.ok(requested.at(-1).includes('proxy-second'), 'the new seek loads its own SDR chunk')
    assert.ok(!requested.some((path) => path.includes('proxy-first')), 'a late replaced conversion is never fetched')
  } finally {
    player.close()
    FakeMedia.isTypeSupported = oldSupported
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('Live opens a long chunk near its edge, not at its start', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const times = Array.from({ length: 40 }, (_, i) => i * 500)
  globalThis.fetch = async () => new Response(bytes(init, ...times.map(fragment)))
  URL.createObjectURL = () => 'blob:edge'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(new FakeVideo(), {})
  try {
    player.updateSession({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 0, chunks: [] })
    await player.startLive()
    await player.live('open', 0, 1)
    assert.equal(media.buffer.appended, 6, 'only the last three seconds of a 20 s chunk are decoded')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('Live follows a growing copy when the browser refuses the chunk itself', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const oldSupported = FakeMedia.isTypeSupported
  // The chunk itself is refused; what is read after that is the copy.
  let copying = false
  FakeMedia.isTypeSupported = () => copying
  const ended = bytes(box('mfra', full('mfro', 0, u32(24))))
  const files = {
    '/one': bytes(init, fragment(0)),
    '/two': bytes(init, fragment(0)),
    '/live-one': bytes(init, fragment(0), fragment(500), fragment(1000), fragment(1500)),
    '/live-two': bytes(init, fragment(0)),
  }
  const requested = []
  globalThis.fetch = async (address) => {
    const url = new URL(address)
    const path = decodeURIComponent(url.pathname)
    const from = Number(url.searchParams.get('piece') ?? 0)
    requested.push(path)
    const file = files[path]
    if (from >= file.length) return new Response(null, { status: 416 })
    return new Response(file.slice(from), { status: 206, headers: { 'Content-Range': `bytes ${from}-${file.length - 1}/${file.length}` } })
  }
  URL.createObjectURL = () => 'blob:copy'
  URL.revokeObjectURL = () => {}
  const states = []
  const asked = []
  const statuses = []
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(new FakeVideo(), {
    onState: (state) => states.push(state),
    onFallback: (status) => statuses.push(status),
    liveCopy: async (file) => { copying = true; asked.push(file); return `live-${file}` },
  })
  try {
    player.updateSession({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 0, chunks: [] })
    await player.startLive()
    await player.live('one', 0, 10)
    assert.equal(requested.filter((path) => path === '/one').length, 1, 'the refused chunk is read once')
    assert.deepEqual(asked, ['one'])
    assert.ok(player.isLive())
    assert.equal(states.at(-1), 'ready')
    assert.ok(!states.includes('codec'))
    const status = statuses.at(-1)
    assert.ok(status.active && !status.converting && !status.sdr, 'an 8-bit clip is never called an SDR preview')

    await player.live('one', 0, 10)
    assert.equal(asked.length, 2, 'every poll keeps the copy going')

    // The chunk rotates while the copy of the old one still has a fragment to come.
    const next = player.live('two', 2000, 10)
    await new Promise((resolve) => setTimeout(resolve, 30))
    files['/live-one'] = bytes(files['/live-one'], fragment(2000), ended)
    await next
    assert.equal(media.buffer.appended, 6, 'the last fragment of the old chunk is not lost at the seam')
    assert.deepEqual(asked, ['one', 'one', 'two'])
    assert.equal(requested.at(-1), '/live-two')
    assert.ok(!requested.includes('/two'), 'the next chunk goes straight to a copy')
  } finally {
    player.close()
    FakeMedia.isTypeSupported = oldSupported
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('Live reports the codec when no copy of the chunk can be made', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldSupported = FakeMedia.isTypeSupported
  FakeMedia.isTypeSupported = () => false
  globalThis.fetch = async () => new Response(bytes(init, fragment(0)))
  const states = []
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(new FakeVideo(), {
    onState: (state) => states.push(state),
    liveCopy: async () => { throw new Error('no encoder') },
  })
  try {
    player.updateSession({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 0, chunks: [] })
    await player.startLive()
    await player.live('one', 0, 10)
    assert.equal(states.at(-1), 'codec')
  } finally {
    player.close()
    FakeMedia.isTypeSupported = oldSupported
    globalThis.fetch = oldFetch
  }
})

test('Live says it is ready when its first fragment was too short to start on', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let file = bytes(init, fragment(0))
  globalThis.fetch = async (_url, options) => {
    const from = Number(/bytes=(\d+)/.exec(options?.headers?.Range ?? '')?.[1] ?? new URL(_url).searchParams.get('piece') ?? 0)
    if (from >= file.length) return new Response(null, { status: 416 })
    return new Response(file.subarray(from), { status: 206, headers: { 'Content-Range': `bytes ${from}-${file.length - 1}/${file.length}` } })
  }
  URL.createObjectURL = () => 'blob:short'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const video = new FakeVideo()
  const states = []
  const player = new TimelinePlayer(video, { onState: (state) => states.push(state) })
  try {
    player.updateSession({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 0, chunks: [] })
    await player.startLive()
    await player.live('open', 0, file.length)
    // The browser draws the first frame, and says so once, before there is enough to play.
    video.dispatchEvent(new Event('loadeddata'))
    assert.deepEqual(states, ['buffering'])
    // Moving to the edge drops the element back to "metadata only" until the seek lands.
    video.readyState = 1
    file = bytes(file, fragment(500), fragment(1000), fragment(1500))
    await player.live('open', 0, file.length)
    assert.deepEqual(states, ['buffering'])
    video.readyState = 4
    video.dispatchEvent(new Event('seeked'))
    assert.deepEqual(states, ['buffering', 'ready'], 'the label would otherwise stay on REPLAY while Live plays')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('Live opened just after a new chunk began starts on the end of the chunk before it', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const run = (count) => bytes(init, ...Array.from({ length: count }, (_, i) => fragment(i * 500)))
  const files = { done: run(20), open: run(1), before: run(20) }
  const asked = []
  globalThis.fetch = async (address) => {
    const url = new URL(address)
    const name = decodeURIComponent(url.pathname.slice(1))
    asked.push(name)
    const data = files[name]
    const from = Number(url.searchParams.get('piece') ?? 0)
    if (from >= data.length) return new Response(null, { status: 416 })
    return new Response(data.subarray(from), { status: 206, headers: { 'Content-Range': `bytes ${from}-${data.length - 1}/${data.length}` } })
  }
  URL.createObjectURL = () => 'blob:young'
  URL.revokeObjectURL = () => {}
  const { TimelinePlayer } = await import('./player.ts')
  const chunk = (file, startMs, endMs) => ({ file, startMs, endMs, published: true, bytes: 1 })
  const video = new FakeVideo()
  const player = new TimelinePlayer(video, {})
  try {
    player.updateSession({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 20000, chunks: [chunk('before', 0, 10000), chunk('done', 10000, 20000)] })
    await player.startLive()
    await player.live('open', 20000, files.open.length)
    assert.equal(video.paused, false, 'Live plays at once instead of waiting for the new chunk to fill')
    assert.equal(media.buffer.appended, 7, 'the last three seconds of the closed chunk, then the open one')
    assert.ok(!asked.includes('before'))
    files.open = run(3)
    await player.live('open', 20000, files.open.length)
    assert.equal(media.buffer.appended, 9, 'the open chunk goes on growing in the same stream')
    // With enough in the open chunk, or a gap before it, nothing else is read.
    for (const [startMs, count] of [[20000, 6], [60000, 1]]) {
      player.stopLive()
      await player.seek(5000)
      asked.length = 0
      files.open = run(count)
      await player.startLive()
      await player.live('open', startMs, files.open.length)
      assert.deepEqual([...new Set(asked)], ['open'])
    }
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('a slow AV1 decoder is asked for a viewing copy with the video size', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const oldSupported = FakeMedia.isTypeSupported
  FakeMedia.isTypeSupported = () => true
  const originalNavigator = Object.getOwnPropertyDescriptor(globalThis, 'navigator')
  const queried = []
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    writable: true,
    value: {
      mediaCapabilities: {
        decodingInfo: async (config) => {
          queried.push(config)
          return { supported: true, smooth: true, powerEfficient: false }
        },
      },
    },
  })
  const entryBody = new Uint8Array(78)
  const entryView = new DataView(entryBody.buffer)
  entryView.setUint16(24, 2560, false)
  entryView.setUint16(26, 1440, false)
  const av1Entry = box('av01', entryBody, box('av1C', Uint8Array.of(0x81, 0x08, 0x00)))
  const av1Init = bytes(
    box('ftyp', str('isom')),
    box('moov', box('trak', tkhd, box('mdia', mdhd, hdlr, box('minf', box('stbl', full('stsd', 0, u32(1), av1Entry)))))),
  )
  globalThis.fetch = async () => new Response(bytes(av1Init, fragment(0)))
  URL.createObjectURL = () => 'blob:av1'
  URL.revokeObjectURL = () => {}
  const states = []
  let fallbackCalls = 0
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(new FakeVideo(), {
    onState: (state) => states.push(state),
    fallback: async (chunk) => {
      fallbackCalls += 1
      return `C:\\cache\\proxy-${chunk.file}.mp4`
    },
  })
  const session = {
    id: 's',
    title: 's',
    availableStartMs: 0,
    availableEndMs: 5000,
    chunks: [{ file: 'av1', startMs: 0, endMs: 5000, published: true, epoch: 0 }],
  }
  try {
    await player.load(session, 0)
    assert.equal(fallbackCalls, 1)
    assert.equal(queried.length, 1)
    assert.equal(queried[0].video.width, 2560)
    assert.equal(queried[0].video.height, 1440)
    assert.equal(queried[0].video.contentType, 'video/mp4; codecs="av01.0.08M.08"')
    assert.ok(!states.some((state) => state === 'codec' || state === 'error'))
  } finally {
    player.close()
    FakeMedia.isTypeSupported = oldSupported
    if (originalNavigator) Object.defineProperty(globalThis, 'navigator', originalNavigator)
    else delete globalThis.navigator
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('an H.264 decoder marked slow still plays natively because the copy target matches', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const oldSupported = FakeMedia.isTypeSupported
  FakeMedia.isTypeSupported = () => true
  const originalNavigator = Object.getOwnPropertyDescriptor(globalThis, 'navigator')
  const queried = []
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    writable: true,
    value: {
      mediaCapabilities: {
        decodingInfo: async (config) => {
          queried.push(config)
          return { supported: true, smooth: true, powerEfficient: false }
        },
      },
    },
  })
  globalThis.fetch = async () => new Response(bytes(init, fragment(0)))
  URL.createObjectURL = () => 'blob:h264'
  URL.revokeObjectURL = () => {}
  const states = []
  let fallbackCalls = 0
  const video = new FakeVideo()
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video, {
    onState: (state) => states.push(state),
    fallback: async (chunk) => {
      fallbackCalls += 1
      return `C:\\cache\\proxy-${chunk.file}.mp4`
    },
  })
  const session = {
    id: 's',
    title: 's',
    availableStartMs: 0,
    availableEndMs: 500,
    chunks: [{ file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 }],
  }
  try {
    await player.load(session, 0)
    await video.play()
    video.dispatchEvent(new Event('loadeddata'))
    assert.equal(fallbackCalls, 0)
    assert.equal(states.at(-1), 'ready')
    assert.ok(!states.some((state) => state === 'codec' || state === 'error'))
  } finally {
    player.close()
    FakeMedia.isTypeSupported = oldSupported
    if (originalNavigator) Object.defineProperty(globalThis, 'navigator', originalNavigator)
    else delete globalThis.navigator
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

// The index times a chunk a few milliseconds longer than its media: a seek to the right end asks past the last picture.
test('a seek just past the last picture lands on it, without a rebuild', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let source = 0
  globalThis.fetch = async () => new Response(bytes(init, fragment(0)))
  URL.createObjectURL = () => `blob:test-${++source}`
  URL.revokeObjectURL = () => {}
  const video = new FakeVideo()
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video)
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 505, chunks: [
    { file: 'first', startMs: 0, endMs: 505, published: true, epoch: 0 },
  ] }
  try {
    await player.load(session, 504)
    assert.equal(video.currentTime, 0.46, 'opening on the end parks on the last picture')
    const opened = video.currentSrc
    video.currentTime = 0.1
    await player.seek(504)
    assert.equal(video.currentSrc, opened, 'no rebuild for footage that is already loaded')
    assert.equal(video.currentTime, 0.46)
    await player.seek(505)
    assert.equal(video.currentSrc, opened)
    assert.equal(video.currentTime, 0.46)
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

// A media buffer that refused a segment is dead: no later append can work, so the player opens a new one, once.
test('a dead media buffer or element is rebuilt once, then reported', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  let source = 0
  globalThis.fetch = async () => new Response(bytes(init, fragment(0)))
  URL.createObjectURL = () => `blob:test-${++source}`
  URL.revokeObjectURL = () => {}
  const video = new FakeVideo()
  const states = []
  const settle = () => new Promise((done) => setTimeout(done, 20))
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video, { onState: (state) => states.push(state) })
  const chunks = [
    { file: 'first', startMs: 0, endMs: 500, published: true, epoch: 0 },
    { file: 'second', startMs: 500, endMs: 1000, published: true, epoch: 0 },
  ]
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 500, chunks: chunks.slice(0, 1) }
  try {
    await player.load(session, 0)
    const first = video.currentSrc
    media.buffer.refuse = true
    await player.append(chunks)
    await settle()
    assert.notEqual(video.currentSrc, first, 'a refused segment opens a new media source')
    assert.equal(media.buffer.appended, 2, 'the new one holds both chunks')
    const second = video.currentSrc
    video.dispatchEvent(new Event('error'))
    await settle()
    assert.equal(video.currentSrc, second, 'it does not rebuild twice in a minute')
    assert.equal(states.at(-1), 'error')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

// A decoder holds its last frames back until it has what follows, or is told nothing does: a paused seek near the end of
// what is appended showed no picture (measured in the running page, readyState 1 and seeking for good).
test('a seek near the end of a run ends the stream; one with footage behind it appends that footage', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  globalThis.fetch = async () => new Response(bytes(init, fragment(0)))
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const settle = () => new Promise((done) => setTimeout(done, 20))
  const video = new FakeVideo()
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video)
  const chunk = (file, startMs, endMs) => ({ file, startMs, endMs, published: true, epoch: 0 })
  try {
    // Six half-second chunks in one run: the window takes four, so two are left behind it.
    const run = [0, 1, 2, 3, 4, 5].map((i) => chunk(`c${i}`, i * 500, (i + 1) * 500))
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 3000, chunks: run }, 0)
    await settle()
    assert.equal(media.ended, 0, 'nothing is ended while the picture is far from the tail')
    await player.seek(1990)
    await settle()
    assert.equal(media.buffer.appended, 6, 'the footage behind the tail is appended')
    await player.seek(2990)
    await settle()
    assert.equal(media.ended, 1, 'the end of the run lets the last frames out')
    // Footage after a hole is another run: this one has ended all the same.
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 9500, chunks: [chunk('a', 0, 500), chunk('b', 9000, 9500)] }, 499)
    await settle()
    assert.equal(media.ended, 1, 'opening on the end of a run ends it')
    // Reached by playing, with no seek near the end: a clip on repeat stalled there and never went back to its start.
    await player.load({ id: 's', title: 's', availableStartMs: 0, availableEndMs: 2000, chunks: run.slice(0, 4) }, 0)
    await settle()
    video.paused = false
    video.dispatchEvent(new Event('timeupdate'))
    await settle()
    assert.equal(media.ended, 0, 'still far from the end')
    video.currentTime = media.buffer.buffered.end(0) - 0.4
    video.dispatchEvent(new Event('timeupdate'))
    await settle()
    assert.equal(media.ended, 1, 'playing into the end of the run ends it')
  } finally {
    player.close()
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('stepping back out of Live stays in the footage Live holds, and reloads once that is published', async () => {
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  const file = bytes(init, fragment(0), fragment(500), fragment(1000), fragment(1500), fragment(2000))
  const asked = []
  globalThis.fetch = async (address) => {
    const url = new URL(address)
    asked.push(decodeURIComponent(url.pathname.slice(1)))
    const from = Number(url.searchParams.get('piece'))
    if (from >= file.length) return new Response(null, { status: 416 })
    return new Response(file.subarray(from), { status: 206, headers: { 'Content-Range': `bytes ${from}-${file.length - 1}/${file.length}` } })
  }
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  try {
    const { TimelinePlayer } = await import('./player.ts')
    const video = new FakeVideo()
    const player = new TimelinePlayer(video)
    const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 0, chunks: [] }
    await player.load(session, 0)
    await player.startLive()
    await player.live('open', 0, file.length)
    const held = player.loaded().endMs
    assert.ok(held > 1000, 'Live holds the open chunk')
    player.stopLive()
    const before = asked.length
    await player.seek(held - 1000)
    assert.equal(asked.length, before, 'nothing is read again')
    assert.equal(player.isLive(), true, 'the stretch is still held')
    assert.ok(Math.abs(video.currentTime - (held - 1000) / 1000) < 0.001, `one second back, not ${video.currentTime}`)
    await player.seek(held - 250)
    assert.equal(asked.length, before, 'the closest a seek may land to the held end stays held too')
    assert.equal(player.isLive(), true)
    await player.seek(held - 1000)
    // Nothing published yet: growth must not append published pieces into the held stretch.
    const appended = media.buffer.appended
    await player.append([{ file: 'open', startMs: 0, endMs: held + 500, published: true, epoch: 0 }, { file: 'after', startMs: held + 500, endMs: held + 1000, published: true, epoch: 0 }])
    assert.equal(media.buffer.appended, appended)
    // The open chunk is published: playing to the end of what is held reloads from the published footage.
    player.updateSession({ ...session, availableEndMs: held + 500, chunks: [{ file: 'open', startMs: 0, endMs: held + 500, published: true, epoch: 0 }] })
    video.paused = false
    video.currentTime = held / 1000 - 0.1
    // At the held end the element is stalled and sends no more time updates: the session news must be enough.
    player.updateSession({ ...session, availableEndMs: held + 500, chunks: [{ file: 'open', startMs: 0, endMs: held + 500, published: true, epoch: 0 }] })
    for (let i = 0; i < 20 && player.isLive(); i++) await new Promise((resolve) => setImmediate(resolve))
    assert.equal(player.isLive(), false, 'the published footage took over')
    player.close()
  } finally {
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})

test('on Linux a seek WebKitGTK lost is asked for again, and a finished one is not', async (t) => {
  t.mock.timers.enable({ apis: ['setTimeout'] })
  const agent = Object.getOwnPropertyDescriptor(globalThis, 'navigator')
  Object.defineProperty(globalThis, 'navigator', { value: { userAgent: 'X11; Linux x86_64' }, configurable: true })
  globalThis.window = {}
  globalThis.MediaSource = FakeMedia
  const oldFetch = globalThis.fetch
  const oldCreate = URL.createObjectURL
  const oldRevoke = URL.revokeObjectURL
  globalThis.fetch = async () => new Response(bytes(init, fragment(0), fragment(500), fragment(1000)))
  URL.createObjectURL = () => 'blob:test'
  URL.revokeObjectURL = () => {}
  const video = new FakeVideo()
  const asked = []
  let now = 0
  Object.defineProperty(video, 'currentTime', { get: () => now, set: (value) => { now = value; asked.push(value); video.dispatchEvent(new Event('seeking')) } })
  Object.defineProperty(video, 'buffered', { get: () => media.buffer.buffered })
  const { TimelinePlayer } = await import('./player.ts')
  const player = new TimelinePlayer(video)
  const session = { id: 's', title: 's', availableStartMs: 0, availableEndMs: 1500, chunks: [{ file: 'a', startMs: 0, endMs: 1500, published: true, epoch: 0 }] }
  try {
    await player.load(session, 400)
    video.seeking = true
    const first = asked.length
    t.mock.timers.tick(500)
    assert.equal(asked.length, first + 1, 'the lost seek is repeated')
    assert.equal(now, 0.4, 'at the same moment')
    t.mock.timers.tick(500)
    assert.equal(asked.length, first + 1, 'the second wait is longer')
    t.mock.timers.tick(500)
    assert.equal(asked.length, first + 2)
    video.seeking = false
    video.dispatchEvent(new Event('seeked'))
    t.mock.timers.tick(60000)
    assert.equal(asked.length, first + 2, 'a finished seek is left alone')
    player.close()
  } finally {
    if (agent) Object.defineProperty(globalThis, 'navigator', agent)
    else delete globalThis.navigator
    globalThis.fetch = oldFetch
    URL.createObjectURL = oldCreate
    URL.revokeObjectURL = oldRevoke
  }
})
