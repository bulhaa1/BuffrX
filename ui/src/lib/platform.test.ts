// Platform words the page shows: Linux says Trash and has no Windows-specific codec notice. Run with `npm test`.
import assert from 'node:assert/strict'
import { test } from 'node:test'
import { pathKey, platformIsLinux } from './platform.ts'

test('Linux and Windows user agents are told apart', () => {
  assert.equal(platformIsLinux('Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36'), true)
  assert.equal(platformIsLinux('Mozilla/5.0 (Windows NT 10.0; Win64; x64) Edg/131.0'), false)
  assert.equal(platformIsLinux(undefined), false)
})

test('Windows path keys ignore case, separators and trailing backslashes', () => {
  assert.equal(pathKey('C:/Clips/A.mp4', false), pathKey('c:\\clips\\a.mp4', false))
  assert.equal(pathKey('C:/Clips/A.mp4', false), 'c:\\clips\\a.mp4')
  assert.equal(pathKey('C:\\Clips\\', false), 'c:\\clips')
  assert.equal(pathKey('C:\\', false), 'c:\\')
})

test('Linux path keys keep case, forward slashes and distinct names', () => {
  assert.equal(pathKey('/clips/A.mp4', true), '/clips/A.mp4')
  assert.notEqual(pathKey('/clips/A.mp4', true), pathKey('/clips/a.mp4', true))
  assert.equal(pathKey('/clips/A.mp4/', true), '/clips/A.mp4')
  assert.equal(pathKey('/', true), '/')
  assert.equal(pathKey('/clips/A\\B.mp4', true), '/clips/A\\B.mp4')
})

test('Windows default folding handles Unicode while ASCII engine keys keep it', () => {
  assert.equal(pathKey('C:\\Ä.MP4', false), 'c:\\ä.mp4')
  assert.equal(pathKey('C:\\Ä.MP4', false, true), 'c:\\Ä.mp4')
})
