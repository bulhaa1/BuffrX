import assert from 'node:assert/strict'
import test from 'node:test'
import { placeToKeep, placeToRestore, RESUME_WITHIN_MS, sessionToRestore } from './resume.ts'

const place = { session: 's', at: 60_000, view: { fromMs: 0, toMs: 120_000 } }

test('a review is kept and comes back; Live and the newest footage are not kept', () => {
  const kept = placeToKeep(place, 600_000, false, 1000)
  assert.equal(placeToRestore(kept, 's', 0, 600_000, 2000).at, 60_000)
  assert.equal(placeToKeep(place, 600_000, true, 1000), '')
  assert.equal(placeToKeep(place, 70_000, false, 1000), '')
  // A clip being made near the newest footage is still worth keeping.
  assert.notEqual(placeToKeep({ ...place, selection: { inMs: 50_000, outMs: 65_000 } }, 70_000, false, 1000), '')
})

test('another session, an old place, gone footage or a broken note restore nothing', () => {
  const kept = placeToKeep({ ...place, selection: { inMs: 50_000, outMs: 65_000 } }, 600_000, false, 1000)
  assert.equal(placeToRestore(kept, 'other', 0, 600_000, 2000), undefined)
  assert.equal(placeToRestore(kept, 's', 0, 600_000, 1000 + RESUME_WITHIN_MS), undefined)
  assert.equal(placeToRestore(kept, 's', 90_000, 600_000, 2000), undefined)
  assert.equal(placeToRestore('not json', 's', 0, 600_000, 2000), undefined)
  assert.equal(placeToRestore(null, 's', 0, 600_000, 2000), undefined)
  // The playhead survives when only the clip's start has been removed.
  assert.equal(placeToRestore(kept, 's', 55_000, 600_000, 2000).selection, undefined)
})

test('opening with no session asked for goes to the one the review was in, unless a newer recording started', () => {
  const kept = placeToKeep(place, 600_000, false, 100_000)
  const old = { id: 's', startedAt: 10 }
  assert.equal(sessionToRestore(kept, [old], 's', 101_000), 's', 'the session still being written')
  assert.equal(sessionToRestore(kept, [old], '', 101_000), 's', 'the buffer is stopped')
  assert.equal(sessionToRestore(kept, [old, { id: 'n', startedAt: 90 }], 'n', 101_000), 's', 'an earlier session was being reviewed')
  assert.equal(sessionToRestore(kept, [old, { id: 'n', startedAt: 101 }], 'n', 102_000), '', 'a new recording started since')
  assert.equal(sessionToRestore(kept, [], '', 101_000), '', 'its footage is gone')
  assert.equal(sessionToRestore(kept, [old], 's', 100_000 + RESUME_WITHIN_MS), '', 'too long ago')
  assert.equal(sessionToRestore('', [old], 's', 101_000), '')
})
