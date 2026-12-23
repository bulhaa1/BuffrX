import assert from 'node:assert/strict'
import { test } from 'node:test'
import { settleMotion } from './motion_blur_gl.ts'

const small = { width: 320, height: 180 }
const scale = { x: 4, y: 4 }
// x, y, fate, changed pixels
const blocks = (x: number, fate: number, changed: number) => new Float32Array(Array.from({ length: 9 }, () => [x, 0, fate, changed]).flat())

test('matched motion comes out in pixels of the frame', () => {
  const settled = settleMotion(blocks(2, 2, 16), 3, 3, small, scale)
  assert.equal(settled.repeated, false)
  assert.equal(settled.vectors[0], 8)
})

test('a cut leaves every vector still, and an unchanged picture is a repeat', () => {
  assert.ok(settleMotion(blocks(2, 1, 16), 3, 3, small, scale).vectors.every((v) => v === 0))
  assert.equal(settleMotion(blocks(0, 0, 0), 3, 3, small, scale).repeated, true)
})
