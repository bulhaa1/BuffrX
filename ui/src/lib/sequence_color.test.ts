// The `--media-info` color conversion's path into the editor sequence. Run with `npm test`.
import assert from 'node:assert/strict'
import { test } from 'node:test'
import { videoColorFromEngine, type VideoColor } from './convert.ts'
import { trimTimelineAt } from './editor_timeline.ts'
import { slotClipIndex } from './playback.ts'
import { split } from './segments.ts'
import {
  clipExportInput,
  clipVideoColor,
  inheritLook,
  newClip,
  moveBlock,
  type ClipSource,
  type SequenceClip,
} from './sequence.ts'

const PQ_RAW = {
  bit_depth: 10,
  primaries: 'bt2020',
  transfer: 'smpte2084',
  matrix: 'bt2020nc',
  range: 'limited',
  classification: 'pq',
  conflict: false,
}
const HLG_RAW = {
  bit_depth: 10,
  primaries: 'bt2020',
  transfer: 'arib-std-b67',
  matrix: 'bt2020nc',
  range: 'limited',
  classification: 'hlg',
  conflict: false,
}
const SDR_RAW = {
  bit_depth: 8,
  primaries: 'bt709',
  transfer: 'bt709',
  matrix: 'bt709',
  range: 'limited',
  classification: 'sdr',
  conflict: false,
}

const unknown: VideoColor = {
  bitDepth: 0,
  primaries: 'unknown',
  transfer: 'unknown',
  matrix: 'unknown',
  range: 'unknown',
  classification: 'ambiguous',
  conflict: false,
}

const source = (path: string): ClipSource => ({
  path,
  name: path.split('/').pop() ?? path,
  duration: 10,
  width: 1920,
  height: 1080,
  fps: 60,
  bytes: 1024,
  audio: [],
})

const clipFrom = (raw: unknown, path = 'clip.mp4'): SequenceClip =>
  newClip({ ...source(path), videoColor: videoColorFromEngine(raw) })

test('converted PQ, HLG and SDR metadata reaches a SequenceClip through newClip', () => {
  const pq = clipFrom(PQ_RAW)
  assert.deepEqual(clipVideoColor(pq), {
    bitDepth: 10,
    primaries: 'bt2020',
    transfer: 'smpte2084',
    matrix: 'bt2020nc',
    range: 'limited',
    classification: 'pq',
    conflict: false,
  })
  const hlg = clipFrom(HLG_RAW)
  assert.deepEqual(clipVideoColor(hlg), {
    bitDepth: 10,
    primaries: 'bt2020',
    transfer: 'arib-std-b67',
    matrix: 'bt2020nc',
    range: 'limited',
    classification: 'hlg',
    conflict: false,
  })
  const sdr = clipFrom(SDR_RAW)
  assert.deepEqual(clipVideoColor(sdr), {
    bitDepth: 8,
    primaries: 'bt709',
    transfer: 'bt709',
    matrix: 'bt709',
    range: 'limited',
    classification: 'sdr',
    conflict: false,
  })
})

test('legacy clips without color metadata stay ambiguous with no path or codec inference', () => {
  for (const path of ['legacy.mp4', 'legacy.mkv', 'legacy.mov']) {
    const convertedLegacy = clipFrom(undefined, path)
    assert.deepEqual(clipVideoColor(convertedLegacy), unknown)
    assert.equal(clipVideoColor(convertedLegacy).classification, 'ambiguous')
    assert.equal(convertedLegacy.videoColor?.classification, 'ambiguous')
    const bareLegacy = newClip(source(path))
    assert.equal(bareLegacy.videoColor, undefined)
    assert.deepEqual(clipVideoColor(bareLegacy), unknown)
  }
})

test('trim, split, duplicate and look inheritance preserve each clip color', () => {
  const pq = clipFrom(PQ_RAW)
  const hlg = clipFrom(HLG_RAW)
  const timelineClip: SequenceClip = { ...pq, timelineSession: 'session-1' }
  const trimmed = trimTimelineAt([timelineClip], 0, 0.5, 'from')
  assert.ok(trimmed)
  assert.deepEqual(clipVideoColor(trimmed[0]), clipVideoColor(pq))
  assert.deepEqual(clipVideoColor(timelineClip), clipVideoColor(pq), 'the undo copy keeps its color')

  const splitResult = split(pq.parts, 5)
  assert.ok(splitResult)
  const splitClip: SequenceClip = { ...pq, parts: splitResult.parts, active: splitResult.active }
  assert.deepEqual(clipVideoColor(splitClip), clipVideoColor(pq))

  const duplicate = newClip({ ...source('copy.mp4'), videoColor: clipVideoColor(pq) })
  assert.deepEqual(clipVideoColor(duplicate), clipVideoColor(pq))
  assert.deepEqual(clipVideoColor(hlg), {
    bitDepth: 10,
    primaries: 'bt2020',
    transfer: 'arib-std-b67',
    matrix: 'bt2020nc',
    range: 'limited',
    classification: 'hlg',
    conflict: false,
  })
  assert.deepEqual(moveBlock([pq, hlg], 0, 1)!.clips.map(clipVideoColor), [clipVideoColor(hlg), clipVideoColor(pq)])
  const inherited = inheritLook(hlg, pq)
  assert.deepEqual(clipVideoColor(inherited), clipVideoColor(hlg))
})

test('replacing a file builds a new clip from fresh color metadata, not the old color', () => {
  const old = clipFrom(PQ_RAW, 'same.mp4')
  const fresh = clipFrom(HLG_RAW, 'same.mp4')
  assert.equal(clipVideoColor(old).classification, 'pq')
  assert.equal(clipVideoColor(fresh).classification, 'hlg')
  assert.notDeepEqual(clipVideoColor(fresh), clipVideoColor(old))
})

test('both sequence slots resolve their own clip color', () => {
  const clips = [clipFrom(PQ_RAW, 'a.mp4'), clipFrom(HLG_RAW, 'b.mp4'), clipFrom(SDR_RAW, 'c.mp4')]
  const slotColor = (active: number, slot: 0 | 1) => {
    const held = slotClipIndex(active, slot, clips.length)
    return held >= 0 ? clipVideoColor(clips[held]) : null
  }
  assert.equal(slotColor(0, 0)?.classification, 'pq')
  assert.equal(slotColor(0, 1)?.classification, 'hlg')
  assert.equal(slotColor(1, 0)?.classification, 'sdr')
  assert.equal(slotColor(1, 1)?.classification, 'hlg')
  assert.equal(slotColor(2, 0)?.classification, 'sdr')
  assert.equal(slotColor(2, 1), null)
})

test('color metadata does not change the serialized export input', () => {
  const colored = clipFrom(PQ_RAW, 'same.mp4')
  const legacy = newClip(source('same.mp4'))
  assert.deepEqual(clipExportInput(colored), clipExportInput(legacy))
  assert.equal(Object.prototype.hasOwnProperty.call(clipExportInput(colored), 'videoColor'), false)
  assert.equal(JSON.stringify(clipExportInput(colored)).includes('smpte2084'), false)
})
