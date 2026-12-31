import assert from 'node:assert/strict'
import { test } from 'node:test'

import { moveClipEdge, sessionIdOf, trimClock } from './model.ts'

test('moving a trim handle changes just that end and stops at the available footage', () => {
  const clip = { inMs: 10000, outMs: 20000 }
  assert.deepEqual(moveClipEdge(clip, 'in', 12000, 500, 30000, 40), { inMs: 12000, outMs: 20000 })
  assert.deepEqual(moveClipEdge(clip, 'out', 18000, 500, 30000, 40), { inMs: 10000, outMs: 18000 })
  assert.deepEqual(moveClipEdge(clip, 'in', -1000, 500, 30000, 40), { inMs: 500, outMs: 20000 })
  assert.deepEqual(moveClipEdge(clip, 'out', 35000, 500, 30000, 40), { inMs: 10000, outMs: 30000 })
  assert.deepEqual(clip, { inMs: 10000, outMs: 20000 })
})

test('trim handles never cross or collapse, even for less than a frame of footage', () => {
  const clip = { inMs: 100, outMs: 300 }
  assert.deepEqual(moveClipEdge(clip, 'in', 500, 0, 500, 40), { inMs: 260, outMs: 300 })
  assert.deepEqual(moveClipEdge(clip, 'out', 0, 0, 500, 40), { inMs: 100, outMs: 140 })
  const short = { inMs: 100, outMs: 110 }
  assert.deepEqual(moveClipEdge(short, 'out', 50, 100, 110, 40), short)
  assert.deepEqual(moveClipEdge(short, 'in', 108, 100, 110, 40), short)
})

test('the trim readout distinguishes individual frames and carries rounded milliseconds', () => {
  assert.equal(trimClock(5016.67), '0:05.017')
  assert.equal(trimClock(59999.9), '1:00.000')
  assert.equal(trimClock(3600123), '1:00:00.123')
})

test('a session media folder names its session', () => {
  assert.equal(sessionIdOf('C:\\data\\sessions\\BuffrX 2026-10-18 14-03-22\\media'), 'BuffrX 2026-10-18 14-03-22')
  assert.equal(sessionIdOf('C:/data/sessions/BuffrX 2026-10-18 14-03-22/media'), 'BuffrX 2026-10-18 14-03-22')
})

test('the Timeline folder names its session too, and a game folder called Timeline does not', () => {
  assert.equal(sessionIdOf('C:\\Videos\\BuffrX\\Timeline\\BuffrX 2026-10-18 14-03-22\\media'), 'BuffrX 2026-10-18 14-03-22')
  assert.equal(sessionIdOf('C:\\Videos\\BuffrX\\Timeline\\Replay 2026-10-18 14-03-22.mp4'), '')
  assert.equal(sessionIdOf('C:\\Videos\\BuffrX\\Timeline'), '')
})

test('an ordinary clip is not a session', () => {
  assert.equal(sessionIdOf('C:\\data\\clips\\CS2\\Replay 2026-10-18 14-03-22.mp4'), '')
  assert.equal(sessionIdOf('C:\\data\\clips\\sessions.mp4'), '')
  assert.equal(sessionIdOf(''), '')
})

test('the folder name is read case-insensitively, and only when an id follows it', () => {
  assert.equal(sessionIdOf('C:\\Data\\Sessions\\abc\\media\\chunk 0.mp4'), 'abc')
  assert.equal(sessionIdOf('C:\\data\\sessions'), '')
  assert.equal(sessionIdOf('C:\\data\\sessions\\'), '')
})

test('Clip at the start of a stretch takes that stretch, not the hole before it', async () => {
  const { clipAround } = await import('./model.ts')
  const { clipStart } = await import('./window.ts')
  const chunk = (startMs, endMs) => ({ file: `${startMs}.mp4`, startMs, endMs, durationMs: endMs - startMs, bytes: 1 })
  const chunks = [chunk(0, 60_000), chunk(150_000, 160_000), chunk(160_000, 220_000)]
  // Just past the hole: forward from the stretch.
  assert.equal(clipStart(chunks, 150_000, 0, 30_000), 150_000)
  assert.deepEqual(clipAround(152_000, clipStart(chunks, 152_000, 0, 30_000), 220_000, 30_000), { inMs: 150_000, outMs: 180_000 })
  // Far enough in that the hole is less than half: the clip ends at the playhead as before.
  assert.equal(clipStart(chunks, 170_000, 0, 30_000), 0)
  // No hole before the playhead: the footage's own start.
  assert.equal(clipStart(chunks, 40_000, 0, 30_000), 0)
})
