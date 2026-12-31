/** Pinned while editing or interacting, manual on a still frame, automatic during playback. */
type ControlsMode = 'pinned' | 'manual' | 'auto'
const IDLE_MS = 2500

export function createControlsVisibility(mode: () => ControlsMode, paint: (hidden: boolean) => void) {
  let hidden = false
  let timer: ReturnType<typeof setTimeout> | undefined

  function cancel() {
    if (timer !== undefined) clearTimeout(timer)
    timer = undefined
  }

  function setHidden(next: boolean) {
    if (hidden === next) return
    hidden = next
    paint(hidden)
  }

  // Live playback reports its state repeatedly. Only user activity restarts the countdown.
  function sync() {
    const current = mode()
    if (current === 'pinned') setHidden(false)
    if (current !== 'auto' || hidden) return cancel()
    if (timer !== undefined) return
    timer = setTimeout(() => {
      timer = undefined
      if (mode() === 'auto') setHidden(true)
    }, IDLE_MS)
  }

  function activity() {
    cancel()
    setHidden(false)
    sync()
  }

  function toggle() {
    if (hidden) return activity()
    if (mode() === 'pinned') return
    cancel()
    setHidden(true)
  }

  return { sync, activity, toggle }
}

/** Handles track every input. Coalesce decoder seeks and slower thumbnail requests separately,
 *  always showing the final target if the user stops moving but keeps holding the handle. */
export function createTrimPreview(show: (atMs: number) => boolean) {
  let timer: ReturnType<typeof setTimeout> | undefined
  let pending: number | undefined
  function flush() {
    timer = undefined
    if (pending === undefined) return
    const at = pending
    pending = undefined
    const buffered = show(at)
    timer = setTimeout(flush, buffered ? 50 : 200)
  }
  return {
    request(at: number) {
      pending = at
      if (timer === undefined) flush()
    },
    cancel() {
      if (timer !== undefined) clearTimeout(timer)
      timer = pending = undefined
    },
  }
}
