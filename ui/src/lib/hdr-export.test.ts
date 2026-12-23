// The HDR export choice rules. Run with `npm test`.
import assert from 'node:assert/strict'
import { test } from 'node:test'
import { hdrExportPlan, jobDynamicRange, type HdrExportPlan } from './hdr-export.ts'

test('SDR-only or empty sequences hide the HDR row and send no field', () => {
  const plan = hdrExportPlan([{ classification: 'sdr', graded: false }])
  assert.deepEqual(plan, { show: false, keepAllowed: false, note: '' })
  assert.deepEqual(hdrExportPlan([]), { show: false, keepAllowed: false, note: '' })
  assert.equal(jobDynamicRange(plan, 'keep'), undefined)
  assert.equal(jobDynamicRange(plan, 'sdr'), undefined)
})

test('HDR mixed with SDR or unknown clips forces SDR', () => {
  for (const other of ['sdr', 'ambiguous']) {
    const plan = hdrExportPlan([
      { classification: 'hdr', graded: false },
      { classification: other, graded: false },
    ])
    assert.deepEqual(plan, {
      show: true,
      keepAllowed: false,
      note: 'Exports in SDR: HDR and SDR clips are joined in SDR.',
    })
    assert.equal(jobDynamicRange(plan, 'keep'), 'sdr')
    assert.equal(jobDynamicRange(plan, 'sdr'), 'sdr')
  }
})

test('all-HDR with any graded clip forces SDR', () => {
  const plan = hdrExportPlan([
    { classification: 'hdr', graded: false },
    { classification: 'hdr', graded: true },
  ])
  assert.deepEqual(plan, { show: true, keepAllowed: false, note: 'Exports in SDR: colour grading works in SDR.' })
  assert.equal(jobDynamicRange(plan, 'keep'), 'sdr')
})

test('unmodified all-HDR keeps the chosen dynamic range', () => {
  const plan = hdrExportPlan([
    { classification: 'hdr', graded: false },
    { classification: 'hdr', graded: false },
  ])
  assert.deepEqual(plan, { show: true, keepAllowed: true, note: '' })
  assert.equal(jobDynamicRange(plan, 'keep'), 'keep')
  assert.equal(jobDynamicRange(plan, 'sdr'), 'sdr')
})

test('engine PQ and HLG classifications count as HDR', () => {
  const plan = hdrExportPlan([
    { classification: 'pq', graded: false },
    { classification: 'hlg', graded: false },
  ])
  assert.deepEqual(plan, { show: true, keepAllowed: false, note: 'Exports in SDR: PQ and HLG clips are joined in SDR.' })
  assert.deepEqual(hdrExportPlan([{ classification: 'pq', graded: false }, { classification: 'pq', graded: false }]),
    { show: true, keepAllowed: true, note: '' })
  const mixed = hdrExportPlan([
    { classification: 'pq', graded: false },
    { classification: 'sdr', graded: false },
  ])
  assert.equal(mixed.keepAllowed, false)
})

test('the field is only sent when the row is shown', () => {
  const hidden: HdrExportPlan = { show: false, keepAllowed: true, note: '' }
  assert.equal(jobDynamicRange(hidden, 'keep'), undefined)
})
