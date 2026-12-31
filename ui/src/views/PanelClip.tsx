import { useCallback, useEffect, useRef, useState } from 'react'
import { onShell, setMediaRoots, shell, type MediaRoot } from '../lib/bridge'
import { themeId } from '../lib/themes'
import { previewCommand } from '../lib/preview'
import { ClipView, type Control } from './Preview'
import { tr } from '../lib/l10n.ts'

// The clip the panel plays: this page runs in WebView2 inside the engine's own window, so there is no window of its
// own and nothing to close but the clip. The engine names the file; the page tells the engine when the picture can
// play or cannot be shown, and when Escape hands the panel back.
export function PanelClip() {
  const [path, setPath] = useState('')
  const [failed, setFailed] = useState(false)
  const [fullscreen, setFullscreen] = useState(false)
  const [canFullscreen, setCanFullscreen] = useState(true)
  const control = useRef<Control | null>(null)
  // The file goes with the report: a late one about the clip before must not count against this one.
  const report = useCallback((state: 'ready' | 'broken', why = '', about = '') => {
    void shell(state === 'ready' ? 'clip_ready' : 'clip_failed', { path: about, reason: why }).catch(() => undefined)
  }, [])
  const toggleFullscreen = useCallback(() => {
    void shell('preview_fullscreen_toggle').catch(() => undefined)
  }, [])

  useEffect(() => {
    let live = true
    void shell<{ files?: string[]; media?: MediaRoot[]; theme?: string; canFullscreen?: boolean }>('get_launch')
      .then((launch) => {
        if (!live) return
        // The folders and the theme come first: the picture's URL is built from the folders, and the page wears the
        // panel's own theme (the ids themes.css keys by).
        setMediaRoots(launch.media ?? [])
        document.documentElement.dataset.theme = themeId(launch.theme)
        setCanFullscreen(launch.canFullscreen !== false)
        const first = launch.files?.[0]
        if (first) setPath(first)
        else {
          // Nothing to play is a failure the panel must hear, or its spinner never ends.
          setFailed(true)
          report('broken', 'no clip was named')
        }
      })
      .catch(() => {
        if (!live) return
        setFailed(true)
        report('broken', 'the panel did not answer')
      })
    const off = onShell('preview-files', (list) => {
      if (!Array.isArray(list) || typeof list[0] !== 'string') return
      setFailed(false)
      setPath(list[0])
    })
    const offFullscreen = onShell('preview-fullscreen', (on) => setFullscreen(on === true))
    const offControl = onShell('clip-control', (cmd) => {
      if (typeof cmd !== 'string') return
      control.current?.reveal()
      if (cmd === 'toggle') control.current?.toggle()
      else if (cmd === 'seek-back') control.current?.seekBy(-5000)
      else if (cmd === 'seek-forward') control.current?.seekBy(5000)
      else if (cmd === 'mute') control.current?.mute()
    })
    return () => {
      live = false
      off()
      offFullscreen()
      offControl()
    }
  }, [report])

  // The preview window's keys that mean something without its chrome: play, seek and mute. Escape hands the panel back.
  useEffect(() => {
    const onKey = (event: KeyboardEvent) => {
      if (event.key === 'Escape') {
        event.preventDefault()
        // The host leaves full screen first when it is on; otherwise Back closes the clip.
        void shell('panel_close').catch(() => undefined)
        return
      }
      // Full screen works even after a transport button took focus; no text field lives on this page.
      if (canFullscreen && (event.key === 'f' || event.key === 'F') && !event.ctrlKey && !event.metaKey && !event.altKey) {
        event.preventDefault()
        control.current?.reveal()
        toggleFullscreen()
        return
      }
      // A focused control keeps the keys it owns: Space on the play button must not also toggle here.
      const target = event.target as HTMLElement | null
      if (target?.closest('input, textarea, select, button, a, [role="dialog"], [role="slider"]')) return
      const command = previewCommand(event, Boolean(path))
      if (!command) return
      event.preventDefault()
      control.current?.reveal()
      if (command.kind === 'toggle') control.current?.toggle()
      else if (command.kind === 'seek') control.current?.seekBy(command.deltaMs)
      else if (command.kind === 'seekTo') control.current?.seekTo(command.edge)
      else if (command.kind === 'mute') control.current?.mute()
      else if (command.kind === 'fullscreen' && canFullscreen) toggleFullscreen()
    }
    window.addEventListener('keydown', onKey)
    return () => window.removeEventListener('keydown', onKey)
  }, [path, canFullscreen, toggleFullscreen])

  const onState = report

  if (!path) return failed ? <div className="preview-root"><div className="preview-notice preview-glass">{tr('This clip could not be shown here.')}</div></div> : null
  return (
    <ClipView
      key={path}
      path={path}
      kind={/\.(png|jpe?g)$/i.test(path) ? 'screenshot' : 'clip'}
      actions={null}
      siblings={false}
      control={control}
      fullscreen={fullscreen}
      onFullscreen={canFullscreen ? toggleFullscreen : undefined}
      onStep={() => undefined}
      embedded
      persistent
      onState={onState}
    />
  )
}
