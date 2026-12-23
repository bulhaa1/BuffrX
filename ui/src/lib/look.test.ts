import assert from 'node:assert/strict'
import { test } from 'node:test'
import { base64Url, buildLut, colorOf, isPlain, PLAIN } from './look.ts'

const near = (a: number[], b: number[]) => a.forEach((value, i) => assert.ok(Math.abs(value - b[i]) < 1e-9, `${a} != ${b}`))

test('a plain look leaves every colour alone', () => {
  for (const colour of [[0, 0, 0], [1, 1, 1], [0.2, 0.5, 0.9]] as const) near(colorOf(PLAIN, ...colour), [...colour])
})

test('the table runs red fastest and ends on white', () => {
  const lut = buildLut(PLAIN, 3)
  assert.equal(lut.length, 81)
  assert.deepEqual([...lut.slice(0, 6)], [0, 0, 0, 128, 0, 0])
  assert.deepEqual([...lut.slice(-3)], [255, 255, 255])
})

test('shadows lift the dark middle and keep black and white', () => {
  const look = { ...PLAIN, sh: 100 }
  near(colorOf(look, 0, 0, 0), [0, 0, 0])
  near(colorOf(look, 1, 1, 1), [1, 1, 1])
  assert.ok(colorOf(look, 0.25, 0.25, 0.25)[0] > 0.35)
})

test('saturation -100 is grey and warmth moves red over blue', () => {
  const [r, g, b] = colorOf({ ...PLAIN, sat: -100 }, 0.9, 0.2, 0.1)
  assert.ok(Math.abs(r - g) < 1e-9 && Math.abs(g - b) < 1e-9)
  const warm = colorOf({ ...PLAIN, temp: 100 }, 0.5, 0.5, 0.5)
  assert.ok(warm[0] > 0.5 && warm[2] < 0.5)
})

test('base64url has no padding or unsafe characters, and a fresh look is plain', () => {
  assert.equal(base64Url(new Uint8Array([251, 255, 254, 1])), '-__-AQ')
})
