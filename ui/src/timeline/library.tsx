// The Timeline's library: the saved clips and screenshots in a list on the left, the chosen one on the right with
// its actions in a slim bar under it. The playback controls are the clip preview's own (views/Preview.tsx).
import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { createRoot } from 'react-dom/client'
import { Icon, type IconName } from '../components/icons'
import { t, useLanguage } from '../lib/i18n'
import { engine, type MediaItem } from '../lib/api'
import { call, onEngine, thumbnailUrl, mediaUrl } from '../lib/bridge'
import { runEngine } from '../lib/media'
import { bytes, day, duration, stem } from '../lib/format'
import { ClipView, type Control, type Info } from '../views/Preview'
import { favoriteKey, shownName } from './names'
import './library.css'

type Tab = 'clip' | 'screenshot'
interface Host {
  share: (item: MediaItem) => void
  /** Esc: back to the Timeline. */
  back: () => void
  /** Explorer was asked for and would open behind the Timeline, which stays on top: close the Timeline. */
  done: () => void
}

/** The small picture that stands for a saved file; none yet for a clip the engine has not drawn. */
const pictureOf = (kind: MediaItem['kind'], file: string, thumbnail: string) =>
  thumbnail ? thumbnailUrl(thumbnail) : kind === 'screenshot' ? mediaUrl(file) : ''

/** Where it came from, when that says something: a game's folder, not the library's own. */
const sourceOf = (item: MediaItem) => (item.folder && !/^(clips|recordings|edits)$/i.test(item.folder) ? item.folder : '')
const clockOf = (item: MediaItem) => new Date(item.mtime * 1000).toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' })

function Thumb({ item }: { item: MediaItem }) {
  const element = useRef<HTMLSpanElement>(null)
  const [thumbnail, setThumbnail] = useState(item.thumbnail)
  const [failed, setFailed] = useState(false)
  useEffect(() => {
    setThumbnail(item.thumbnail)
    setFailed(false)
  }, [item.file, item.thumbnail])
  // The engine makes a clip's picture when its row comes into view, never for the whole library at once.
  useEffect(() => {
    if (thumbnail || item.kind !== 'clip' || !element.current) return
    let active = true
    const observer = new IntersectionObserver((entries) => {
      if (!entries.some((entry) => entry.isIntersecting)) return
      observer.disconnect()
      void call<{ thumbnail: string }>('clips.thumbnail', { file: item.file }).then((reply) => {
        if (active && reply.thumbnail) setThumbnail(reply.thumbnail.split(/[\\/]/).pop() ?? '')
      }).catch(() => {})
    }, { rootMargin: '160px' })
    observer.observe(element.current)
    return () => { active = false; observer.disconnect() }
  }, [item.file, item.kind, thumbnail])
  const src = pictureOf(item.kind, item.file, thumbnail)
  return <span ref={element} className="tl-thumb">
    {src && !failed
      ? <img src={src} alt="" loading="lazy" decoding="async" draggable={false} onError={() => setFailed(true)} />
      : <Icon name={item.kind === 'clip' ? 'film' : 'image'} size={24} />}
    {item.kind === 'clip' && item.duration > 0 && <span className="tl-thumb-length">{duration(item.duration)}</span>}
    {item.kind === 'clip' && item.hdr && <span className="tl-thumb-hdr">HDR</span>}
  </span>
}

function Action({ icon, label, onClick, pressed, danger, onBlur, children }: {
  icon: IconName
  label: string
  onClick: () => void
  pressed?: boolean
  danger?: boolean
  onBlur?: () => void
  children?: string
}) {
  return <button type="button" className={danger ? 'tl-act danger' : 'tl-act'} title={t(label)} aria-label={t(label)} aria-pressed={pressed} onClick={onClick} onBlur={onBlur}>
    <Icon name={icon} size={18} />{children}
  </button>
}

function Library({ share, back, done }: Host) {
  const [tab, setTab] = useState<Tab>('clip')
  const [videos, setVideos] = useState<MediaItem[] | null>(null)
  const [shots, setShots] = useState<MediaItem[] | null>(null)
  const [picked, setPicked] = useState('')
  const [query, setQuery] = useState('')
  const [game, setGame] = useState('')
  const [favorites, setFavorites] = useState<Set<string>>(new Set())
  const [info, setInfo] = useState<Info | 'failed'>()
  const language = useLanguage()
  const [error, setError] = useState('')
  const [notice, setNotice] = useState('')
  const [renaming, setRenaming] = useState<string | null>(null)
  const [deleting, setDeleting] = useState(false)
  // The player lets go of the file while it is renamed or deleted.
  const [working, setWorking] = useState(false)
  const control = useRef<Control | null>(null)

  const load = useCallback(async () => {
    try {
      const [a, b] = await Promise.all([engine.videos(), engine.screenshots()])
      setVideos(a); setShots(b)
    } catch {
      setError('Could not load the library.')
    }
  }, [])
  useEffect(() => {
    void load()
    void call<{ files?: string[] }>('ui.favorites').then((reply) => setFavorites(new Set((reply.files ?? []).map(favoriteKey)))).catch(() => {})
    return onEngine('library.changed', () => void load())
  }, [load])

  const all = tab === 'clip' ? videos : shots
  const games = useMemo(() => [...new Set((all ?? []).map(sourceOf).filter(Boolean))].sort(), [all])
  const items = useMemo(() => {
    const needle = query.trim().toLowerCase()
    return (all ?? [])
      .filter((item) => (!game || sourceOf(item) === game)
        && (!needle || `${stem(item.name)} ${shownName(item.name, item.mtime)} ${sourceOf(item)}`.toLowerCase().includes(needle)))
      .sort((a, b) => b.mtime - a.mtime)
  }, [all, game, query])
  const groups = useMemo(() => {
    const out: { label: string; items: MediaItem[] }[] = []
    for (const item of items) {
      const label = day(item.mtime) || t('Earlier')
      const last = out[out.length - 1]
      if (last && last.label === label) last.items.push(item)
      else out.push({ label, items: [item] })
    }
    return out
  }, [items, language])
  const selected = all?.find((item) => item.file === picked)
  const file = selected?.file
  const index = items.findIndex((item) => item.file === picked)
  const starred = Boolean(file && favorites.has(favoriteKey(file)))

  const choose = (next: string) => { setPicked(next); setRenaming(null); setDeleting(false); setNotice(''); setError('') }
  const step = (delta: number) => {
    const next = items[index + delta]
    if (next) choose(next.file)
  }
  const switchTab = (next: Tab) => { setTab(next); setGame(''); choose('') }

  useEffect(() => {
    setInfo(undefined)
    if (!selected || selected.kind !== 'clip') return
    let active = true
    // Stepping through the list must not start one engine probe per file: only the one that stays is read.
    const timer = window.setTimeout(() => {
      void runEngine(['--media-info', selected.file]).then((result) => {
        if (active) setInfo((result as { ok?: boolean }).ok ? result as Info : 'failed')
      }).catch(() => { if (active) setInfo('failed') })
    }, 150)
    return () => { active = false; window.clearTimeout(timer) }
  }, [file])
  useEffect(() => {
    if (!notice) return
    const timer = window.setTimeout(() => setNotice(''), 3000)
    return () => window.clearTimeout(timer)
  }, [notice])
  useEffect(() => {
    const key = (event: KeyboardEvent) => {
      if (document.body.classList.contains('sharing')) return
      const target = event.target
      const typing = target instanceof HTMLElement && Boolean(target.closest('input,textarea,select'))
      if (event.key === 'Escape') {
        event.preventDefault(); event.stopPropagation()
        if (renaming !== null || deleting) { setRenaming(null); setDeleting(false) }
        else back()
        return
      }
      if (typing || selected?.kind !== 'clip') return
      if (event.key === ' ') {
        if (target instanceof HTMLElement && target.matches('button:focus-visible')) return
        event.preventDefault(); event.stopPropagation(); control.current?.toggle()
      } else if (event.key === 'ArrowLeft' || event.key === 'ArrowRight') {
        event.preventDefault(); event.stopPropagation()
        control.current?.seekBy((event.key === 'ArrowLeft' ? -1 : 1) * (event.shiftKey ? 10000 : 5000))
      } else if (event.key.toLowerCase() === 'm') {
        event.preventDefault(); event.stopPropagation(); control.current?.mute()
      }
    }
    window.addEventListener('keydown', key, true)
    return () => window.removeEventListener('keydown', key, true)
  }, [back, selected, renaming, deleting])

  const setFavorite = async (path: string, on: boolean) => {
    setFavorites((old) => {
      const next = new Set(old)
      if (on) next.add(favoriteKey(path))
      else next.delete(favoriteKey(path))
      return next
    })
    await call('ui.favorite', { file: path, on })
  }
  const toggleStar = () => {
    if (file) void setFavorite(file, !starred).catch(() => setError('The favorite was not changed.'))
  }
  const copy = () => {
    if (!file) return
    setError('')
    void engine.copy([file]).then(() => setNotice('Copied')).catch(() => setError('The file was not copied.'))
  }
  const reveal = () => {
    if (selected) void engine.reveal(selected).then(done).catch(() => setError('The folder did not open.'))
  }
  // A favorite is kept by path: after the file operation the star follows, and losing only the star is not
  // reported as a failed rename or delete.
  const unstar = (path: string) => void setFavorite(path, false).catch(() => {})
  const rename = async () => {
    const name = renaming?.trim()
    setRenaming(null)
    if (!selected || !name || name === stem(selected.name)) return
    const old = selected.file
    setWorking(true); setError('')
    try {
      const reply = await engine.rename(selected, name)
      if (starred) { unstar(old); void setFavorite(reply.file, true).catch(() => {}) }
      await load()
      setPicked(reply.file)
      void engine.notifyLibrary().catch(() => {})
    } catch {
      setError('The file was not renamed.')
    } finally {
      setWorking(false)
    }
  }
  const trash = async () => {
    setDeleting(false)
    if (!selected) return
    const next = items[index + 1] ?? items[index - 1]
    setWorking(true); setError('')
    try {
      await engine.trash(selected)
      if (starred) unstar(selected.file)
      await load()
      setPicked(next?.file ?? '')
      void engine.notifyLibrary().catch(() => {})
    } catch {
      setError('The file was not deleted.')
    } finally {
      setWorking(false)
    }
  }

  const count = (list: MediaItem[] | null) => <small>{list?.length ?? ''}</small>
  const ambient = selected ? pictureOf(selected.kind, selected.file, selected.thumbnail) : ''
  return <div className="tl-lib">
    {ambient && <div key={ambient} className="tl-ambient" aria-hidden="true" style={{ backgroundImage: `url(${JSON.stringify(ambient)})` }} />}
    <aside className="tl-list" aria-label={t('Saved media')}>
      <div className="tl-seg" role="tablist">
        <button type="button" role="tab" aria-selected={tab === 'clip'} onClick={() => switchTab('clip')}>{t('Videos')} {count(videos)}</button>
        <button type="button" role="tab" aria-selected={tab === 'screenshot'} onClick={() => switchTab('screenshot')}>{t('Screenshots')} {count(shots)}</button>
      </div>
      <div className="tl-filter">
        <input type="search" placeholder={t('Search')} aria-label={t('Search')} value={query} onChange={(event) => setQuery(event.target.value)} />
        <select aria-label={t('Game')} value={game} onChange={(event) => setGame(event.target.value)}>
          <option value="">{t('All games')}</option>
          {games.map((name) => <option key={name} value={name}>{name}</option>)}
        </select>
      </div>
      <div className="tl-rows">
        {all === null
          ? <p className="tl-note">{t('Loading…')}</p>
          : items.length === 0
            ? <p className="tl-note">{t(all.length ? 'Nothing matches' : tab === 'clip' ? 'No videos saved yet' : 'No screenshots saved yet')}</p>
            : groups.map((group) => <section key={group.label}>
              <h3>{group.label}</h3>
              <div className={tab === 'clip' ? 'tl-videos' : 'tl-shots'}>
                {group.items.map((item) => <button key={item.file} type="button" className="tl-row" aria-current={item.file === picked} title={stem(item.name)} onClick={() => choose(item.file)}>
                  <Thumb item={item} />
                  {tab === 'clip'
                    ? <span className="tl-row-text"><span>{shownName(item.name, item.mtime)}</span><small>{[sourceOf(item), bytes(item.size)].filter(Boolean).join(' · ')}</small></span>
                    : <span className="tl-row-text"><small>{[clockOf(item), sourceOf(item)].filter(Boolean).join(' · ')}</small></span>}
                </button>)}
              </div>
            </section>)}
      </div>
    </aside>
    <div className="tl-main">
      <div id="timeline-library-preview">
        {selected && !working
          ? <ClipView key={selected.file} path={selected.file} kind={selected.kind} details={info} actions={null}
              siblings={false} control={control} fullscreen={false} onStep={() => {}} embedded persistent />
          : <p className="tl-note">{t(working ? 'Working…' : tab === 'clip' ? 'Choose a video' : 'Choose a screenshot')}</p>}
      </div>
      {error && <p className="tl-note tl-error" role="alert">{t(error)}</p>}
      {selected && <div className="tl-bar">
        <div className="tl-bar-name">
          {renaming === null
            ? <>
              <strong title={stem(selected.name)}>{shownName(selected.name, selected.mtime)}</strong>
              {selected.hdr && <span className="tl-bar-hdr">HDR</span>}
              <small role="status">{t(notice) || [sourceOf(selected), shownName(selected.name, selected.mtime) === stem(selected.name) ? clockOf(selected) : '', bytes(selected.size)].filter(Boolean).join(' · ')}</small>
            </>
            : <input className="tl-rename" aria-label={t('New name')} autoFocus value={renaming}
                onChange={(event) => setRenaming(event.target.value)}
                onFocus={(event) => event.currentTarget.select()}
                onBlur={() => setRenaming(null)}
                onKeyDown={(event) => { if (event.key === 'Enter') void rename() }} />}
        </div>
        <div className="tl-bar-step">
          <button type="button" className="tl-act" aria-label={t('Previous')} title={t('Previous')} disabled={index <= 0} onClick={() => step(-1)}><Icon name="chevronLeft" size={16} /></button>
          <span>{index >= 0 ? `${index + 1} / ${items.length}` : ''}</span>
          <button type="button" className="tl-act" aria-label={t('Next')} title={t('Next')} disabled={index < 0 || index >= items.length - 1} onClick={() => step(1)}><Icon name="chevronRight" size={16} /></button>
        </div>
        <div className="tl-bar-actions">
          <Action icon="star" label={starred ? 'Remove from favorites' : 'Add to favorites'} pressed={starred} onClick={toggleStar} />
          <Action icon="share" label="Share" onClick={() => share(selected)} />
          <Action icon="copy" label="Copy" onClick={copy} />
          <Action icon="folder" label="Show in folder (closes the Timeline)" onClick={reveal} />
          <Action icon="edit" label="Rename" onClick={() => setRenaming(stem(selected.name))} />
          <Action icon="trash" label={deleting ? 'Press again to delete' : 'Delete'} danger={deleting} onBlur={() => setDeleting(false)} onClick={() => (deleting ? void trash() : setDeleting(true))}>{deleting ? t('Delete?') : ''}</Action>
        </div>
      </div>}
    </div>
  </div>
}

export function mountLibrary(element: HTMLElement, host: Host) {
  const root = createRoot(element)
  root.render(<Library {...host} />)
  return () => root.unmount()
}
