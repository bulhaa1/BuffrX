import assert from 'node:assert/strict'
import test from 'node:test'
import { createControlsVisibility, createTrimPreview } from './controls.ts'

test('a rapid trim shows the last requested picture and release cancels any stale preview', (t) => {
  t.mock.timers.enable({ apis: ['setTimeout'] })
  const shown = []
  const preview = createTrimPreview(at => { shown.push(at); return true })
  preview.request(0)
  preview.request(1000)
  preview.request(2000)
  assert.deepEqual(shown, [0])
  t.mock.timers.tick(60)
  assert.deepEqual(shown, [0, 2000])
  preview.request(3000)
  preview.cancel()
  t.mock.timers.tick(500)
  assert.deepEqual(shown, [0, 2000])
  preview.request(4000)
  assert.deepEqual(shown, [0, 2000, 4000])
  preview.cancel()
})

function viewer(t) {
  t.mock.timers.enable({ apis: ['setTimeout'] })
  const changes = []
  let mode = 'auto'
  const controls = createControlsVisibility(() => mode, (hidden) => changes.push(hidden))
  controls.sync()
  return {
    controls, changes,
    wait: (ms) => t.mock.timers.tick(ms),
    setMode(next) { mode = next; controls.sync() },
  }
}

test('only input postpones the fade, even when the live player keeps updating', (t) => {
  const { controls, changes, wait } = viewer(t)
  wait(2400)
  controls.activity()
  wait(2400)
  controls.sync()
  assert.deepEqual(changes, [])
  wait(100)
  assert.deepEqual(changes, [true])
  controls.sync()
  wait(5000)
  controls.activity()
  controls.activity()
  assert.deepEqual(changes, [true, false])
  wait(2500)
  assert.deepEqual(changes, [true, false, true])
})

test('manual hide works paused and can be reversed immediately by H or input', (t) => {
  const { controls, changes, wait, setMode } = viewer(t)
  setMode('manual')
  wait(5000)
  controls.toggle()
  controls.sync()
  wait(5000)
  assert.deepEqual(changes, [true])
  controls.toggle()
  controls.toggle()
  controls.activity()
  wait(5000)
  assert.deepEqual(changes, [true, false, true, false])
})

test('a drag, trim or open menu pins the controls and gives a fresh delay on return', (t) => {
  const { controls, changes, wait, setMode } = viewer(t)
  wait(2300)
  setMode('pinned')
  controls.toggle()
  wait(5000)
  setMode('auto')
  wait(2499)
  assert.deepEqual(changes, [])
  wait(1)
  setMode('pinned')
  assert.deepEqual(changes, [true, false])
})

test('pausing reveals the picture controls and cancels any outstanding fade', (t) => {
  const { controls, changes, wait, setMode } = viewer(t)
  wait(2500)
  setMode('manual')
  controls.activity()
  wait(5000)
  assert.deepEqual(changes, [true, false])
  setMode('auto')
  wait(2000)
  controls.toggle()
  controls.toggle()
  wait(500)
  assert.deepEqual(changes, [true, false, true, false])
})
