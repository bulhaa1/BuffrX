// The export tab's file name: one Windows name, always .mp4, never a path or a device. Run with `npm test`.
import assert from 'node:assert/strict'
import { test } from 'node:test'
import { copyFolder, editName, exportFileName, inFolder } from './filename.ts'

test('a plain name is saved as typed, with the extension added', () => {
  assert.deepEqual(exportFileName('Replay-edit'), { name: 'Replay-edit.mp4', error: '' })
  assert.deepEqual(exportFileName('The Long Take'), { name: 'The Long Take.mp4', error: '' })
})

test('the extension is kept, not doubled, and its case is left alone', () => {
  assert.deepEqual(exportFileName('clip.mp4'), { name: 'clip.mp4', error: '' })
  assert.deepEqual(exportFileName('clip.MP4'), { name: 'clip.MP4', error: '' })
  assert.deepEqual(exportFileName('clip.mkv'), { name: 'clip.mkv.mp4', error: '' })
})

test('a name that is empty or only spaces is refused', () => {
  assert.equal(exportFileName('').error, 'Give the copy a name first.')
  assert.equal(exportFileName('   ').error, 'Give the copy a name first.')
  assert.equal(exportFileName('.mp4').error, 'Give the copy a name first.')
})

test('separators, traversal and the characters Windows refuses are refused with a reason', () => {
  for (const value of ['a/b', 'a\\b', '..\\..\\clip', '../clip', 'clip?.mp4', 'a:b', 'a|b', 'a*b', 'a"b', 'a<b', 'a>b']) {
    assert.ok(exportFileName(value).error, `${value} is refused`)
    assert.equal(exportFileName(value).name, '', `${value} gives no file name`)
  }
  assert.equal(exportFileName('..').error, 'A file name cannot be . or ..')
})

test('a Windows device name cannot be a clip', () => {
  for (const value of ['CON', 'con.mp4', 'CON.txt.mp4', 'NUL .clip', 'COM¹.mp4', 'PRN', 'aux.mp4', 'NUL', 'COM1', 'com9.mp4', 'LPT1', 'lpt9.mp4', 'CON ']) {
    assert.match(exportFileName(value).error, /device name/, `${value} is a device`)
  }
  // Not the device: only an exact name (before the extension) is.
  assert.equal(exportFileName('console.mp4').error, '')
  assert.equal(exportFileName('COM10.mp4').error, '')
})

test('a trailing dot is refused; a dot inside the name is not', () => {
  assert.equal(exportFileName('clip.').error, 'A file name cannot end with a dot or a space.')
  assert.deepEqual(exportFileName('clip.1'), { name: 'clip.1.mp4', error: '' })
  assert.deepEqual(exportFileName('clip..mp4'), { name: 'clip..mp4', error: '' })
})

test('a name too long for Windows says so', () => {
  assert.ok(exportFileName('a'.repeat(201)).error)
  assert.equal(exportFileName('a'.repeat(200)).error, '')
})

test('a copy is saved beside the file it came from', () => {
  assert.equal(copyFolder('C:\\Videos\\BuffrX\\Counter-Strike 2\\Replay 2026-11-12 15-05-40.mp4', 'C:\\Videos\\BuffrX'), 'C:\\Videos\\BuffrX\\Counter-Strike 2')
  assert.equal(copyFolder('C:/Videos/BuffrX/Desktop/x.mp4', 'C:\\Videos\\BuffrX'), 'C:\\Videos\\BuffrX\\Desktop')
  assert.equal(copyFolder('x.mp4', 'C:\\Videos\\BuffrX'), 'C:\\Videos\\BuffrX')
})

test('a Linux path keeps its own separator', () => {
  assert.equal(copyFolder('/home/x/Videos/BuffrX/Hades/a.mp4', '/home/x/Videos/BuffrX', undefined, true), '/home/x/Videos/BuffrX/Hades')
  assert.equal(copyFolder('/home/x/Videos/BuffrX/Timeline/s 1/media/a.mp4', '/home/x/Videos/BuffrX', undefined, true), '/home/x/Videos/BuffrX')
  assert.equal(inFolder('/home/x/data', 'cache', 'a.m4a'), '/home/x/data/cache/a.m4a')
  assert.equal(inFolder('C:\\data', 'cache', 'a.m4a'), 'C:\\data\\cache\\a.m4a')
})

test('library containment matches Windows paths without case or separator sensitivity', () => {
  assert.equal(copyFolder('C:/Clips/Sub/a.mp4', 'C:\\clips', ['C:\\clips'], false), 'C:\\Clips\\Sub')
  assert.equal(copyFolder('c:\\clips\\sub\\a.mp4', 'C:\\CLIPS\\', ['C:\\CLIPS\\'], false), 'c:\\clips\\sub')
  assert.equal(copyFolder('C:\\clips-old\\a.mp4', 'C:\\clips', ['C:\\clips'], false), 'C:\\clips')
  assert.equal(copyFolder('C:\\clips\\a.mp4', 'C:\\', ['C:\\'], false), 'C:\\clips')
})

test('library containment matches Linux paths with case and separator boundaries', () => {
  assert.equal(copyFolder('/clips/Sub/a.mp4', '/clips', ['/clips'], true), '/clips/Sub')
  assert.equal(copyFolder('/clips/a.mp4', '/clips/', ['/clips/'], true), '/clips')
  assert.equal(copyFolder('/Clips/Sub/a.mp4', '/clips', ['/clips'], true), '/clips')
  assert.equal(copyFolder('/clips-old/a.mp4', '/clips', ['/clips'], true), '/clips')
  assert.equal(copyFolder('/clips/a.mp4', '/home/x/clips', ['/'], true), '/clips')
})

test('a file dropped from outside the library is copied into the clips folder, where exports are allowed', () => {
  assert.equal(copyFolder('C:\\Users\\x\\Downloads\\a.mp4', 'C:\\Videos\\BuffrX'), 'C:\\Videos\\BuffrX')
  const roots = ['C:\\Videos\\BuffrX', 'D:\\Shots']
  assert.equal(copyFolder('D:\\Shots\\Counter-Strike 2\\s.png', 'C:\\Videos\\BuffrX', roots), 'D:\\Shots\\Counter-Strike 2')
  assert.equal(copyFolder('C:\\Videos\\BuffrX-old\\a.mp4', 'C:\\Videos\\BuffrX', roots), 'C:\\Videos\\BuffrX')
  assert.equal(copyFolder('c:/videos/buffrx/CS2/a.mp4', 'C:\\Videos\\BuffrX', roots), 'c:\\videos\\buffrx\\CS2')
})

test('a copy of the Timeline footage goes to the clips folder, never into the Timeline', () => {
  assert.equal(copyFolder('C:\\Videos\\BuffrX\\Timeline\\BuffrX 2026-11-12 10-00-00\\media\\a.mp4', 'C:\\Videos\\BuffrX'), 'C:\\Videos\\BuffrX')
  assert.equal(copyFolder('C:\\Videos\\BuffrX\\sessions\\BuffrX 2026-11-12 10-00-00\\media', 'C:\\Videos\\BuffrX'), 'C:\\Videos\\BuffrX')
  assert.equal(copyFolder('C:\\Videos\\BuffrX\\Timeline\\a.mp4', 'C:\\Videos\\BuffrX'), 'C:\\Videos\\BuffrX\\Timeline')
})

test('an edit is named for its clip', () => {
  assert.equal(editName('Replay 2026-11-12 15-05-40'), 'Replay 2026-11-12 15-05-40 (edit)')
})
