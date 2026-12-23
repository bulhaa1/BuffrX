import assert from 'node:assert/strict'
import { test } from 'node:test'
import { createTimelineSdrProxy } from './proxy.ts'

const collect = (map, event, handler) => {
  if (!map.has(event)) map.set(event, new Set())
  map.get(event).add(handler)
  return () => map.get(event)?.delete(handler)
}

function fakeTransport(reply = {}) {
  const handlers = new Map()
  const calls = []
  const cancelled = []
  const unlistened = []
  let nextId = 1
  let pending = null
  const transport = {
    handlers,
    calls,
    cancelled,
    unlistened,
    reply,
    pendingReply: (promise) => { pending = promise },
    emit: (event, payload) => {
      for (const handler of [...(handlers.get(event) ?? [])]) handler(payload)
    },
    transport: {
      invoke: async (command, args) => {
        calls.push({ command, args })
        if (command === 'media_cancel') {
          cancelled.push(args.id)
          return null
        }
        if (command === 'timeline_preview_proxy') {
          if (pending) return pending
          if (transport.reply.cached) return transport.reply
          return transport.reply.id ? transport.reply : { output: 'proxy.mp4', id: nextId++, ...transport.reply }
        }
        throw new Error(`unexpected command ${command}`)
      },
      listen: async (event, handler) => {
        const off = collect(handlers, event, handler)
        return () => {
          unlistened.push(event)
          off()
        }
      },
    },
  }
  return transport
}

const chunk = { file: 'C:\\Videos\\BuffrX\\Timeline\\s\\media\\chunk.mp4', startMs: 1000, endMs: 6000, published: true, epoch: 0 }
const quiet = () => {}
const tick = () => new Promise((resolve) => setImmediate(resolve))
const waitFor = async (condition) => {
  for (let i = 0; i < 100 && !condition(); i++) await tick()
  assert.ok(condition(), 'the expected proxy call happened')
}
const settle = async () => {
  for (let i = 0; i < 5; i++) await tick()
}

test('cached SDR preview copies return the cache path without starting a conversion', async () => {
  const fake = fakeTransport({ output: 'C:\\cache\\cached.mp4', cached: true, id: undefined })
  const proxy = createTimelineSdrProxy(fake.transport)
  const progress = []
  try {
    const output = await proxy.prepare(chunk, new AbortController().signal, (value) => progress.push(value))
    assert.equal(output, 'C:\\cache\\cached.mp4')
    assert.deepEqual(progress, [1])
    assert.equal(fake.cancelled.length, 0)
    assert.equal(fake.calls.filter((call) => call.command === 'timeline_preview_proxy').length, 1)
  } finally {
    proxy.close()
  }
})

test('a conversion reports early progress and done before the start reply reaches the page', async () => {
  const fake = fakeTransport()
  let release
  const waiting = new Promise((resolve) => { release = resolve })
  fake.pendingReply(waiting)
  const proxy = createTimelineSdrProxy(fake.transport)
  const progress = []
  try {
    const pending = proxy.prepare(chunk, new AbortController().signal, (value) => progress.push(value))
    await waitFor(() => fake.calls.some((call) => call.command === 'timeline_preview_proxy'))
    await settle()
    fake.emit('media-progress', { id: 4, value: 0.5 })
    fake.emit('media-done', { id: 4, ok: true, output: 'C:\\cache\\proxy.mp4' })
    release({ output: 'C:\\cache\\proxy.mp4', id: 4 })
    assert.equal(await pending, 'C:\\cache\\proxy.mp4')
    assert.deepEqual(progress, [0.5])
    assert.equal(fake.cancelled.length, 0)
  } finally {
    proxy.close()
  }
})

test('a failed conversion rejects with its reason and ignores later aborts', async () => {
  const fake = fakeTransport()
  const proxy = createTimelineSdrProxy(fake.transport)
  const abort = new AbortController()
  try {
    const pending = proxy.prepare(chunk, abort.signal, quiet)
    await waitFor(() => fake.calls.some((call) => call.command === 'timeline_preview_proxy'))
    await settle()
    fake.emit('media-done', { id: 1, ok: false, error: 'the decoder refused the chunk' })
    await assert.rejects(pending, /the decoder refused the chunk/)
    abort.abort()
    assert.equal(fake.cancelled.length, 0, 'a settled request is not cancelled by a late signal')
  } finally {
    proxy.close()
  }
})

test('aborting a pending conversion cancels its export and close unlistens every event', async () => {
  const fake = fakeTransport()
  const proxy = createTimelineSdrProxy(fake.transport)
  const abort = new AbortController()
  const pending = proxy.prepare(chunk, abort.signal, quiet)
  await waitFor(() => fake.calls.some((call) => call.command === 'timeline_preview_proxy'))
  await settle()
  abort.abort()
  await assert.rejects(pending, (error) => error.name === 'AbortError')
  assert.deepEqual(fake.cancelled, [1])
  proxy.close()
  assert.equal(fake.handlers.get('media-progress')?.size, 0)
  assert.equal(fake.handlers.get('media-done')?.size, 0)
  assert.deepEqual(fake.unlistened.sort(), ['media-done', 'media-progress'])
})

test('closing cancels an active conversion and drops later events', async () => {
  const fake = fakeTransport()
  const proxy = createTimelineSdrProxy(fake.transport)
  const pending = proxy.prepare(chunk, new AbortController().signal, quiet)
  await waitFor(() => fake.calls.some((call) => call.command === 'timeline_preview_proxy'))
  await settle()
  proxy.close()
  await assert.rejects(pending, (error) => error.name === 'AbortError')
  assert.deepEqual(fake.cancelled, [1])
  fake.emit('media-done', { id: 1, ok: true, output: 'late.mp4' })
  assert.equal(fake.handlers.get('media-done')?.size, 0)
})

test('a newer conversion cancels the older one instead of running two at once', async () => {
  const fake = fakeTransport()
  const proxy = createTimelineSdrProxy(fake.transport)
  try {
    const first = proxy.prepare(chunk, new AbortController().signal, quiet)
    await waitFor(() => fake.calls.length >= 1)
    await settle()
    const second = proxy.prepare(chunk, new AbortController().signal, quiet)
    const firstRejected = assert.rejects(first, /superseded/)
    await waitFor(() => fake.calls.filter((call) => call.command === 'timeline_preview_proxy').length >= 2)
    await settle()
    await firstRejected
    assert.deepEqual(fake.cancelled, [1])
    fake.emit('media-done', { id: 2, ok: true, output: 'C:\\cache\\second.mp4' })
    assert.equal(await second, 'C:\\cache\\second.mp4')
  } finally {
    proxy.close()
  }
})

test('a seek waits for the previous start reply before invoking a new conversion', async () => {
  const fake = fakeTransport()
  const proxy = createTimelineSdrProxy(fake.transport)
  const abort = new AbortController()
  let release
  fake.pendingReply(new Promise((resolve) => { release = resolve }))
  const starts = () => fake.calls.filter((call) => call.command === 'timeline_preview_proxy').length
  try {
    const first = proxy.prepare(chunk, abort.signal, quiet)
    await waitFor(() => starts() === 1)
    abort.abort()
    await assert.rejects(first, (error) => error.name === 'AbortError')
    fake.pendingReply(null)
    const second = proxy.prepare({ ...chunk, file: 'next.mp4' }, new AbortController().signal, quiet)
    await settle()
    assert.equal(starts(), 1, 'the stale start cannot cancel an export from a newer seek')
    release({ output: 'old.mp4', id: 40 })
    await waitFor(() => starts() === 2)
    await settle()
    assert.deepEqual(fake.cancelled, [40])
    fake.emit('media-done', { id: 1, ok: true, output: 'new.mp4' })
    assert.equal(await second, 'new.mp4')
  } finally {
    proxy.close()
  }
})
