// A clip or screenshot thumbnail: the engine's cached one, or a screenshot itself, an icon while neither
// loads. The editor's file bin and library picker show these.
import clsx from 'clsx'
import { useEffect, useState } from 'react'
import { Icon } from './icons'
import type { MediaItem } from '../lib/api'
import { call, thumbnailUrl, mediaUrl } from '../lib/bridge'
import { tr } from '../lib/l10n.ts'

export function Thumb({ item, className }: { item: Pick<MediaItem, 'kind' | 'file' | 'thumbnail' | 'hdr'>; className?: string }) {
  const [failed, setFailed] = useState(false)
  // F10: the picture fades in over the surface when it loads, instead of popping in (the motion tokens in index.css).
  const [loaded, setLoaded] = useState(false)
  // A thumbnail the engine made; for a screenshot without one, the image itself.
  const src = item.thumbnail ? thumbnailUrl(item.thumbnail) : item.kind === 'screenshot' ? mediaUrl(item.file) : ''
  useEffect(() => {
    setFailed(false)
    setLoaded(false)
  }, [src])
  return (
    <div className={clsx('relative overflow-hidden bg-canvas', className)}>
      {src && !failed ? (
        <img
          src={src}
          alt=""
          loading="lazy"
          decoding="async"
          draggable={false}
          // A picture the browser had already decoded can finish before React attaches onLoad: it is checked once here too.
          ref={(img) => {
            if (img?.complete && img.naturalWidth > 0) setLoaded(true)
          }}
          onLoad={() => setLoaded(true)}
          onError={() => setFailed(true)}
          className={clsx('h-full w-full object-cover transition-opacity [transition-duration:var(--bx-dur-base)] [transition-timing-function:var(--bx-ease-out)]', loaded ? 'opacity-100' : 'opacity-0')}
        />
      ) : item.kind === 'clip' ? (
        <MadeThumb file={item.file} />
      ) : (
        <Blank icon="image" />
      )}
      {item.hdr && (
        <span
          className="pointer-events-none absolute left-1 top-1 z-10 border border-accent bg-canvas px-1 text-[10px] font-bold leading-[14px] text-ink"
          title={tr('HDR video')}
        >
          {tr('HDR')}
        </span>
      )}
    </div>
  )
}

function Blank({ icon }: { icon: 'film' | 'image' }) {
  return (
    <div className="grid h-full w-full place-items-center text-line-strong">
      <Icon name={icon} size={26} />
    </div>
  )
}

/** A clip the engine has no picture of yet: it is asked to make one, and the icon stands in until then. */
function MadeThumb({ file }: { file: string }) {
  const url = useClipThumbnail(file)
  return url ? <img src={url} alt="" draggable={false} className="h-full w-full object-cover" /> : <Blank icon="film" />
}

const named = new Map<string, string>()
// One picture at a time: a rail of new clips would otherwise ask for all of them at once and most would be told "busy".
let line: Promise<unknown> = Promise.resolve()

/** The engine's thumbnail of a clip known only by its path, as a URL; '' until it is made. The engine reads HEVC,
 *  which the page cannot, and a second <video> would tone-map HDR on the whole page. */
export function useClipThumbnail(file: string): string {
  // The last name is shown while it is asked again, so a block that moves on the timeline does not blink.
  const [name, setName] = useState(() => named.get(file) ?? '')
  useEffect(() => {
    let timer = 0
    let active = true
    setName(named.get(file) ?? '')
    // The media lock being busy is the one failure worth another try; a file outside the library stays blank.
    const ask = (tries: number) => {
      line = line.then(async () => {
        if (!active) return
        try {
          const reply = await call<{ thumbnail: string }>('clips.thumbnail', { file })
          const found = reply.thumbnail?.split(/[\\/]/).pop() ?? ''
          if (found) named.set(file, found)
          if (active) setName(found)
        } catch (reason) {
          if (active && tries > 1 && /busy/i.test(String(reason))) timer = window.setTimeout(() => ask(tries - 1), 1500)
        }
      })
    }
    ask(4)
    return () => { active = false; window.clearTimeout(timer) }
  }, [file])
  return name ? thumbnailUrl(name) : ''
}

/** The same picture as an element, for places that show one still. */
export function ClipThumb({ file, hdr, className }: { file: string; hdr?: boolean; className?: string }) {
  const url = useClipThumbnail(file)
  return (
    <div className={clsx('relative overflow-hidden bg-canvas', className)}>
      {url && <img src={url} alt="" draggable={false} className="h-full w-full object-cover" />}
      {hdr && <span className="pointer-events-none absolute left-1 top-1 z-10 border border-accent bg-canvas px-1 text-[10px] font-bold leading-[14px] text-ink" title={tr('HDR video')}>{tr('HDR')}</span>}
    </div>
  )
}
