import assert from 'node:assert/strict'
import { test } from 'node:test'
import { estimateBytes, exportShape, exportSize, sizeText } from './export_size.ts'
import { PLAIN } from './look.ts'
import { newClip } from './sequence.ts'

const clip = newClip({ path: 'a.mp4', name: 'a', duration: 60, width: 2560, height: 1440, fps: 60, bytes: 225_000_000, videoKbps: 30000, audio: [] })
const original = { size: null }

test('an untouched clip is copied: its share of the file it came from', () => {
  assert.equal(estimateBytes([{ ...clip, parts: [[0, 30]] }], original, 0, false), 112_500_000)
})

test('an encoded save follows the source rate, the pixels, the quality and the length', () => {
  const graded = { ...clip, look: { ...PLAIN, blur: 100 } }
  assert.equal(estimateBytes([graded], original, 0, false), 225_000_000)
  assert.equal(estimateBytes([graded], { size: { width: 1280, height: 720 } }, 0.65, false), 225_000_000 / 4 * 0.65)
})

test('a Discord save lands under its limit, and too long a one asks for under 200 kbit/s', () => {
  const shape = exportShape('discord', [clip], null, clip)
  assert.deepEqual(shape.size, { width: 1280, height: 720 })
  assert.ok(estimateBytes([clip], shape, 0, false) < 10 * 1024 * 1024)
  assert.ok(exportShape('discord', [{ ...clip, parts: [[0, 600]] }], null, clip).video_kbps! < 200)
  assert.equal(sizeText(estimateBytes([clip], shape, 0, false)), '8.3 MB') // no sound track, so its share is left unused
})

test('an Original join keeps a cropped first frame at its even size', () => {
  const crop = { x: 12, y: 8, width: 1001, height: 1081 }
  const first = { ...clip, crop }
  const join = [first, clip]
  const size = exportSize(join, crop, 'original')
  assert.deepEqual(size, { width: 1000, height: 1080 })
  assert.deepEqual(exportShape('original', join, size, crop).size, size)
  assert.deepEqual(exportShape('discord', join, size, crop).size, { width: 666, height: 720 })
  assert.equal(exportSize([first], crop, 'original'), null)
  assert.equal(exportSize([clip, clip], clip, 'original'), null)
  assert.deepEqual(exportSize(join, crop, '720'), { width: 666, height: 720 })
  assert.deepEqual(exportSize(join, crop, '1440'), size)
  assert.equal(exportSize([first], crop, '1440'), null)
  const small = { x: 0, y: 0, width: 600, height: 601 }
  assert.deepEqual(exportShape('discord', [{ ...clip, crop: small }, clip], null, small).size, { width: 600, height: 600 })
  assert.equal(exportShape('discord', [{ ...clip, crop: small }], null, small).size, null)
})
