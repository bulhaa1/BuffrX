import assert from 'node:assert/strict'
import { test } from 'node:test'
import { playbackCopyPreference, preferPlaybackCopy } from './capabilities.ts'

test('playbackCopyPreference only asks for a copy when the target codec differs', () => {
  const slow = { supported: true, smooth: true, powerEfficient: false }
  assert.equal(playbackCopyPreference('avc1.640033', false, slow), false)
  assert.equal(playbackCopyPreference('av01.0.08M.08', false, slow), true)
  assert.equal(playbackCopyPreference('av01.0.08M.10', true, slow), false)
  assert.equal(playbackCopyPreference('hvc1.1.6.L93.B0', false, slow), true)
  assert.equal(playbackCopyPreference('hvc1.2.4.L120.B0', false, slow), true)
  assert.equal(playbackCopyPreference('hvc1.1.6.L93.B0', true, slow), true)
  assert.equal(playbackCopyPreference('av01.0.08M.08', false, { supported: true, smooth: true, powerEfficient: true }), false)
  assert.equal(playbackCopyPreference('av01.0.08M.08', false, { supported: true, smooth: false, powerEfficient: true }), true)
  assert.equal(playbackCopyPreference('av01.0.08M.08', false, { supported: false, smooth: true, powerEfficient: true }), true)
  assert.equal(playbackCopyPreference('av01.0.08M.08', false, null), false)
  assert.equal(playbackCopyPreference('av01.0.08M.08', false, undefined), false)
})

test('preferPlaybackCopy handles missing, failing, slow, aborted and successful hints', async () => {
  assert.equal(await preferPlaybackCopy('av01.0.08M.08', false, { mediaCapabilities: {} }), false)
  assert.equal(
    await preferPlaybackCopy('av01.0.08M.08', false, {
      mediaCapabilities: { decodingInfo: async () => { throw new Error('no hint') } },
    }),
    false,
  )
  assert.equal(
    await preferPlaybackCopy('av01.0.08M.08', false, {
      timeoutMs: 20,
      mediaCapabilities: { decodingInfo: () => new Promise(() => {}) },
    }),
    false,
  )
  const aborted = new AbortController()
  aborted.abort()
  assert.equal(
    await preferPlaybackCopy('av01.0.08M.08', false, {
      signal: aborted.signal,
      mediaCapabilities: { decodingInfo: async () => ({ supported: true, smooth: true, powerEfficient: false }) },
    }),
    false,
  )
  const queried = []
  const result = await preferPlaybackCopy('av01.0.08M.08', false, {
    width: 2560,
    height: 1440,
    bitrate: 12000000,
    framerate: 60,
    mediaCapabilities: {
      decodingInfo: async (config) => {
        queried.push(config)
        return { supported: true, smooth: true, powerEfficient: false }
      },
    },
  })
  assert.equal(result, true)
  assert.equal(queried.length, 1)
  assert.deepEqual(queried[0], {
    type: 'media-source',
    video: {
      contentType: 'video/mp4; codecs="av01.0.08M.08"',
      width: 2560,
      height: 1440,
      bitrate: 12000000,
      framerate: 60,
    },
  })
})
