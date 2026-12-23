// Typed conversion of the engine's additive `video_color` media-info object. Run with `npm test`.
import assert from 'node:assert/strict'
import { test } from 'node:test'
import { videoColorFromEngine } from './convert.ts'

const unknown = {
  bitDepth: 0,
  primaries: 'unknown',
  transfer: 'unknown',
  matrix: 'unknown',
  range: 'unknown',
  classification: 'ambiguous',
  conflict: false,
}

const hdr10 = {
  bit_depth: 10,
  primaries: 'bt2020',
  transfer: 'smpte2084',
  matrix: 'bt2020nc',
  range: 'limited',
  classification: 'pq',
  conflict: false,
}

test('legacy missing, null and non-object color payloads stay unknown and ambiguous', () => {
  for (const raw of [undefined, null, 'pq', 42, []]) {
    assert.deepEqual(videoColorFromEngine(raw), unknown)
  }
})

test('a well-formed HDR10 payload converts snake_case to the typed camelCase shape', () => {
  assert.deepEqual(videoColorFromEngine(hdr10), {
    bitDepth: 10,
    primaries: 'bt2020',
    transfer: 'smpte2084',
    matrix: 'bt2020nc',
    range: 'limited',
    classification: 'pq',
    conflict: false,
  })
})

test('SDR and HLG classifications follow the transfer and stay typed', () => {
  assert.deepEqual(videoColorFromEngine({
    bit_depth: 8,
    primaries: 'bt709',
    transfer: 'bt709',
    matrix: 'bt709',
    range: 'limited',
    classification: 'sdr',
    conflict: false,
  }), {
    bitDepth: 8,
    primaries: 'bt709',
    transfer: 'bt709',
    matrix: 'bt709',
    range: 'limited',
    classification: 'sdr',
    conflict: false,
  })
  assert.equal(videoColorFromEngine({
    bit_depth: 10,
    primaries: 'bt2020',
    transfer: 'arib-std-b67',
    matrix: 'bt2020nc',
    range: 'limited',
    classification: 'hlg',
    conflict: false,
  }).classification, 'hlg')
})

test('a valid ambiguous payload is not marked as a conflict', () => {
  assert.deepEqual(videoColorFromEngine({
    bit_depth: 0,
    primaries: 'unknown',
    transfer: 'unknown',
    matrix: 'unknown',
    range: 'unknown',
    classification: 'ambiguous',
    conflict: false,
  }), unknown)
})

test('a stream/frame conflict never reports PQ or HLG', () => {
  const converted = videoColorFromEngine({ ...hdr10, conflict: true })
  assert.equal(converted.classification, 'ambiguous')
  assert.equal(converted.conflict, true)
  assert.equal(converted.transfer, 'smpte2084')
})

test('malformed fields fall back to unknown values and stay ambiguous and untrusted', () => {
  const converted = videoColorFromEngine({
    bit_depth: '10',
    primaries: 9,
    transfer: 'bogus',
    matrix: null,
    range: 'tv',
    classification: 'hdr',
    conflict: 'false',
  })
  assert.deepEqual(converted, { ...unknown, conflict: true })
})

test('partial, missing and mismatched classification payloads are ambiguous', () => {
  assert.deepEqual(videoColorFromEngine({ transfer: 'smpte2084' }), {
    ...unknown,
    transfer: 'smpte2084',
    conflict: true,
  })
  const mismatched = videoColorFromEngine({ ...hdr10, classification: 'sdr' })
  assert.equal(mismatched.classification, 'ambiguous')
  assert.equal(mismatched.conflict, true)
  const inventedHdr = videoColorFromEngine({
    bit_depth: 10,
    primaries: 'bt709',
    transfer: 'bt709',
    matrix: 'bt709',
    range: 'limited',
    classification: 'pq',
    conflict: false,
  })
  assert.equal(inventedHdr.classification, 'ambiguous')
  assert.equal(inventedHdr.conflict, true)
})

test('unknown extra fields are ignored and returned objects are independent', () => {
  const first = videoColorFromEngine({ ...hdr10, future_field: true })
  first.primaries = 'bt709'
  assert.equal(videoColorFromEngine({ ...hdr10 }).primaries, 'bt2020')
})
