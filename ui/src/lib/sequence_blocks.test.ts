import assert from 'node:assert/strict'
import { test } from 'node:test'
import { blocksOf, dragCrop, dropSlot, exportInputs, moveBlock, newClip, sequenceLength, startOver } from './sequence.ts'
import { partUnder, sameParts } from './segments.ts'
import { PLAIN } from './look.ts'

const clip = (path: string, duration: number) => newClip({ path, name: path, duration, width: 1920, height: 1080, fps: 60, bytes: 1, audio: [] })

test('blocks lie end to end, one per kept part, after each clip speed', () => {
  const a = { ...clip('a', 30), parts: [[0, 10], [20, 30]] as [number, number][], speed: 2 }
  const b = clip('b', 8)
  const blocks = blocksOf([a, b])
  assert.deepEqual(blocks.map((x) => [x.clip, x.part, x.start, x.length]), [[0, 0, 0, 5], [0, 1, 5, 5], [1, 0, 10, 8]])
  assert.equal(blocks.at(-1)!.start + blocks.at(-1)!.length, sequenceLength([a, b]))
})

test('transitions and effects reach the export as each clip\'s own seconds', () => {
  const source = (path: string) => ({ path, name: path, duration: 10, width: 1920, height: 1080, fps: 60, bytes: 1, audio: [] })
  const a = { ...newClip(source('a.mp4')), parts: [[2, 8] as [number, number]], speed: 2 }
  const b = { ...newClip(source('b.mp4')), transition: 'flash' as const, look: { ...PLAIN, sh: 40, blur: 50 } }
  const [first, second] = exportInputs([a, b])
  assert.deepEqual([first.fade_out, first.fade_out_white, first.fade_in], [0.25, true, undefined])
  assert.deepEqual([second.fade_in, second.fade_in_white, second.blur], [0.25, true, 50])
  assert.ok((second.lut?.length ?? 0) > 1000)
  assert.equal(first.lut, undefined)
})

test('a block moves past other clips, splits its clip only when it must, and joins back', () => {
  const a = { ...clip('A', 30), parts: [[0, 10], [10, 20], [20, 30]] as [number, number][] }
  const b = clip('b', 8)
  const moved = moveBlock([a, b], 0, 3)!
  assert.deepEqual(moved.clips.map((c) => [c.id, c.parts]), [['a', [[10, 20], [20, 30]]], ['b', [[0, 8]]], ['a#2', [[0, 10]]]])
  assert.deepEqual([moved.clip, moved.part], [2, 0])
  assert.deepEqual(exportInputs(moved.clips).map((input) => [input.input, input.segments]), [['A', [[10, 20], [20, 30]]], ['b', [[0, 8]]], ['A', [[0, 10]]]])
  const back = moveBlock(moved.clips, 3, 0)!
  assert.deepEqual(back.clips.map((c) => [c.id, c.parts.length]), [['a', 3], ['b', 1]])
  assert.equal(sequenceLength(back.clips), sequenceLength([a, b]))
})

test('parts of one file put out of source order become two clips; unlike edits never join', () => {
  const a = { ...clip('a', 20), parts: [[0, 10], [10, 20]] as [number, number][] }
  assert.deepEqual(moveBlock([a], 1, 0)!.clips.map((c) => c.parts), [[[10, 20]], [[0, 10]]])
  const slow = { ...clip('a', 20), id: 'a#2', parts: [[10, 20]] as [number, number][], speed: 0.5 }
  const two = moveBlock([{ ...a, parts: [[0, 10]] as [number, number][] }, clip('b', 5), slow], 1, 2)!
  assert.equal(two.clips.length, 3)
  assert.equal(moveBlock([a], 0, 0), null)
})

test('the drop slot follows the middles of the other blocks', () => {
  assert.equal(dropSlot([10, 10, 10], 0, 6), 0)
  assert.equal(dropSlot([10, 10, 10], 0, 16), 1)
  assert.equal(dropSlot([10, 10, 10], 0, 26), 2)
  assert.equal(dropSlot([10, 10, 10], 2, 4), 0)
  assert.equal(dropSlot([10, 10, 10], 2, 16), 2)
  assert.equal(dropSlot([10, 10, 10], 1, 14), 1)
})

test('a move keeps the active part of clips it did not move, joined or split', () => {
  const a = { ...clip('a', 30), parts: [[0, 10], [10, 20], [20, 30]] as [number, number][], active: 2 }
  const b = { ...clip('b', 20), parts: [[0, 10], [10, 20]] as [number, number][], active: 1 }
  const c = clip('c', 8)
  const joined = moveBlock([c, a, b], 0, 3)!
  assert.deepEqual(joined.clips.map((entry) => [entry.id, entry.parts.length, entry.active]), [['a', 3, 2], ['c', 1, 0], ['b', 2, 1]])
  const split = moveBlock([c, a], 0, 1)!
  assert.deepEqual(split.clips.map((entry) => [entry.id, entry.parts, entry.active]), [
    ['a', [[0, 10]], 0],
    ['c', [[0, 8]], 0],
    ['a#2', [[10, 20], [20, 30]], 1],
  ])
})

test('undo and redo walk whole edits; a gesture is one step and a selection is none', async () => {
  const { change, edited, EMPTY_HISTORY, forget, peek, redo, undo } = await import('./history.ts')
  const a = clip('a', 10)
  const added = change(EMPTY_HISTORY, (now) => ({ ...now, clips: [a] }), { added: true })
  assert.equal(edited(added), false)
  const one = change(added, (now) => ({ ...now, clips: [{ ...a, speed: 2 }] }), { key: 'speed' })
  const two = change(one, (now) => ({ ...now, clips: [{ ...a, speed: 0.5 }] }), { key: 'speed' })
  assert.equal(two.past.length, 2)
  assert.equal(peek(two, (now) => ({ ...now, clips: [...now.clips] })).past.length, 2)
  assert.equal(change(two, (now) => now), two)
  assert.equal(undo(two).now.clips[0].speed, 1)
  assert.equal(redo(undo(two)).now.clips[0].speed, 0.5)
  assert.equal(edited(undo(two)), false)
  assert.equal(edited(forget(two)), true)
  assert.equal(forget(two).past.length, 0)
})

test('a locked crop keeps the corner opposite the one in hand, and stays in the frame', () => {
  const frame = { width: 1920, height: 1080 }
  const start = { x: 400, y: 200, width: 640, height: 360 }
  const nw = dragCrop(frame, start, 'nw', -160, 0, 16 / 9)
  assert.deepEqual(nw, { x: 240, y: 110, width: 800, height: 450 })
  assert.deepEqual(dragCrop(frame, start, 'se', 0, 90, 16 / 9), { x: 400, y: 200, width: 800, height: 450 })
  const far = dragCrop(frame, start, 'se', 9000, 9000, 16 / 9)
  assert.ok(far.x === 400 && far.y === 200 && far.x + far.width <= 1920 && far.y + far.height <= 1080)
  const tall = dragCrop(frame, { x: 0, y: 0, width: 608, height: 1080 }, 'nw', -9000, -9000, 9 / 16)
  assert.deepEqual([tall.x, tall.y, tall.height], [0, 0, 1080])
})

test('a key acts on the part under the playhead, the last one at the clip end', () => {
  const parts: [number, number][] = [[0, 5], [8, 12]]
  assert.equal(partUnder(parts, 2), 0)
  assert.equal(partUnder(parts, 8), 1)
  assert.equal(partUnder(parts, 12), 1)
  assert.equal(partUnder(parts, 6), 0)
  assert.ok(sameParts(parts, [[0, 5], [8, 12]]))
  assert.ok(!sameParts(parts, [[0, 5]]))
})

test('starting a clip over keeps its place and its Timeline session', () => {
  const source = { path: 'C:/c/a.mp4', name: 'a.mp4', duration: 10, width: 1920, height: 1080, fps: 60, bytes: 1, audio: [] }
  const clip = { ...newClip(source), id: 'a#2', transition: 'fade' as const, timelineSession: 's1', parts: [[1, 2]] as [number, number][], speed: 2 }
  const next = startOver(clip)
  assert.deepEqual([next.id, next.transition, next.timelineSession, next.speed, next.parts], ['a#2', 'fade', 's1', 1, [[0, 10]]])
})
