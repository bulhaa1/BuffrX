// The window this page lives in. Frameless everywhere, so the interface draws its own titlebar and
// these are its buttons. In a browser (dev bridge, mock) every call is a quiet no-op.

import { shell, transport } from './bridge'

async function current() {
  if (transport !== 'tauri') return null
  const { getCurrentWindow } = await import('@tauri-apps/api/window')
  return getCurrentWindow()
}

const INTERACTIVE = 'button, a, input, select, textarea, [role="button"], [role="slider"], [role="tab"], [data-no-drag]'

/** Mouse-down on the titlebar: move the window unless a control was pressed; double-click maximises. */
export async function titlebarMouseDown(event: React.MouseEvent, maximise = true) {
  if (event.button !== 0) return
  if ((event.target as HTMLElement).closest(INTERACTIVE)) return
  if (globalThis.window.__BUFFRX_EMBEDDED) {
    await shell(event.detail === 2 && maximise ? 'parent_expand' : 'parent_drag')
    return
  }
  const window = await current()
  if (!window) return
  if (event.detail === 2 && maximise) await window.toggleMaximize()
  else await window.startDragging()
}

export async function minimise() {
  if (window.__BUFFRX_EMBEDDED) { await shell('parent_minimise'); return }
  await (await current())?.minimize()
}

export async function toggleMaximise() {
  if (window.__BUFFRX_EMBEDDED) { await shell('parent_expand'); return }
  await (await current())?.toggleMaximize()
}

/** Closes the window: the editor process ends with it and gives back everything it used. */
export async function close() {
  await (await current())?.close()
}

/** Fullscreen is the monitor, not a bigger window: the preview's picture gets the whole screen. The
 *  host lifts the editor's design max on the way in and puts it back on the way out. */
export async function setFullscreen(on: boolean) {
  if (transport !== 'tauri') return false
  try {
    return await shell<boolean>('preview_fullscreen', { on })
  } catch {
    return false
  }
}

const frame = () => new Promise(requestAnimationFrame)
/** A page that is not drawn (a minimised window) never ends a fade or gets a frame, and full screen must still work after it. */
const atMost = (ms: number, work: Promise<unknown>) => Promise.race([work, new Promise((done) => setTimeout(done, ms))])
let switching = Promise.resolve()
let sameSize = false

/** Goes in or out of full screen behind a short fade. The window and its page never change in the same frame: for a frame or two the
 *  old picture is seen in the new window, small in a corner or cut off. The page is covered for those, and takes its new shape
 *  (`show`) in the frame that has the new size. */
export function switchFullscreen(on: boolean, show: () => void) {
  switching = switching.then(async () => {
    const cover = document.createElement('div')
    cover.className = 'bx-cover'
    document.body.append(cover)
    const fade = (opacity: string) => {
      void cover.offsetWidth  // the transition starts from the opacity drawn so far
      cover.style.opacity = opacity
      return atMost(400, Promise.allSettled(cover.getAnimations().map((a) => a.finished)))  // a cancelled one rejects
    }
    await fade('1')
    await atMost(100, frame().then(frame))  // on the screen before the window moves
    await new Promise<void>((done) => {
      const once = () => {
        window.removeEventListener('resize', once)
        clearTimeout(late)
        done()
        show()
      }
      window.addEventListener('resize', once)
      // An expanded window over a hidden taskbar has the screen's size already, and a browser keeps its own: no resize comes.
      if (on) sameSize = Math.abs(innerWidth - screen.width) <= 1 && Math.abs(innerHeight - screen.height) <= 1
      const late = setTimeout(once, transport === 'tauri' && !sameSize ? 300 : 0)
      void setFullscreen(on)
    })
    await atMost(100, frame().then(frame))
    await fade('0')
    cover.remove()
  })
}

export async function isFullscreen() {
  if (transport !== 'tauri') return false
  try {
    return await shell<boolean>('preview_fullscreen_state')
  } catch {
    return false
  }
}
