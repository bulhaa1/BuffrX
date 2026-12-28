import assert from 'node:assert/strict'
import { test } from 'node:test'
import { favoriteKey, shownName } from './names.ts'

test('favoriteKey matches the engine path key: backslashes, ASCII lower case, no trailing separator', () => {
  assert.equal(favoriteKey('C:/Clips/Game/Ace.MP4', false), 'c:\\clips\\game\\ace.mp4')
  assert.equal(favoriteKey('C:\\Clips\\', false), 'c:\\clips')
  assert.equal(favoriteKey('C:\\', false), 'c:\\')
  assert.equal(favoriteKey('C:\\Ä.mp4', false), 'c:\\Ä.mp4')
})

test('favoriteKey keeps case and slash separators on Linux', () => {
  assert.equal(favoriteKey('/clips/A.mp4', true), '/clips/A.mp4')
  assert.notEqual(favoriteKey('/clips/A.mp4', true), favoriteKey('/clips/a.mp4', true))
  assert.equal(favoriteKey('/clips/A.mp4/', true), '/clips/A.mp4')
  assert.equal(favoriteKey('/', true), '/')
})

test('shownName shortens automatic names and leaves chosen ones alone', () => {
  const at = new Date(2026, 11, 21, 23, 8, 12).getTime() / 1000
  const time = new Date(at * 1000).toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' })
  assert.equal(shownName('Replay 2026-12-21 23-08-12.mp4', at), `Replay · ${time}`)
  assert.equal(shownName('Recording 2026-12-21 23-08-12 (2).mkv', at), `Recording · ${time}`)
  assert.equal(shownName('2026-12-21 23-08-12.png', at), time)
  assert.equal(shownName('Ace on Ascent.mp4', at), 'Ace on Ascent')
  assert.equal(shownName('Replay 2026-12-21 23-08-12 (edit).mp4', at), 'Replay 2026-12-21 23-08-12 (edit)')
})
