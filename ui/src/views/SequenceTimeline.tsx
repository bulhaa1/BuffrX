// The sequence's timeline in two parts. On top, the order: every kept part of every clip as a block, dragged to any
// place. Under it, the clip under the playhead in its own time: a trim lane with a grip on each end of each kept part,
// and one lane for each sound track.

import clsx from 'clsx'
import { useEffect, useImperativeHandle, useMemo, useRef, useState, type ReactNode, type Ref } from 'react'
import { createPortal } from 'react-dom'
import { useClipThumbnail } from '../components/thumb'
import { audibleRows, audioLayout, trackName, type AudioTrack } from '../lib/audio'
import { simpleTitle } from '../lib/clip_label'
import { duration } from '../lib/format'
import type { MediaProbe } from '../lib/media_queue'
import { columnsIn, columnsOf, peakRange, sharedScale } from '../lib/peaks'
import { moveEdge, movePart, type Part } from '../lib/segments'
import { blocksOf, clipStart, dropSlot, playsAsRecorded, sequenceLength, type SequenceClip } from '../lib/sequence'
import { fileName } from '../lib/format'
import { Slider } from '../components/ui'
import { clampView, ratioAtTime, rulerSteps, snapToKeyframe, spanOfZoom, timeAtRatio, viewAtSpan, zoomOfSpan, zoomView, type TimelineView } from '../lib/timeline_view'
import { localNumber, tr, trf } from '../lib/l10n.ts'

const transitionName = (transition: string) => (transition === 'fade' ? tr('fade') : transition === 'flash' ? tr('flash') : tr('cut'))

export const GUTTER = 128
const GRIP = 18

/** A ruler's marks: a tall line and a label at each step, and small lines dividing the step. */
function RulerMarks({ start, span, width }: { start: number; span: number; width: number }) {
  if (width <= 0) return null
  const perSecond = width / Math.max(0.001, span)
  const { label, minor } = rulerSteps(perSecond)
  const marks: number[] = []
  for (let k = Math.ceil(start / label - 1e-9); k * label <= start + span + 1e-9; k++) marks.push(k * label)
  const name = (t: number) => {
    if (label >= 1) return duration(t)
    const whole = Math.floor(t + 1e-9)
    return `${duration(whole)}.${Math.round((t - whole) * 10) % 10}`
  }
  const shift = -start * perSecond
  return (
    <div aria-hidden="true" className="pointer-events-none absolute inset-0">
      <div
        className="absolute inset-0"
        style={{
          backgroundImage: 'linear-gradient(90deg, var(--bx-line) 1px, transparent 1px), linear-gradient(90deg, var(--bx-line) 1px, transparent 1px)',
          backgroundRepeat: 'repeat-x',
          backgroundSize: `${label * perSecond}px 100%, ${minor * perSecond}px 4px`,
          backgroundPosition: `${shift}px 0, ${shift}px 100%`,
        }}
      />
      {marks
        .filter((t) => (t - start) * perSecond < width - 36)
        .map((t) => (
          <span key={t} className="num absolute top-[2px] text-[11px] leading-none text-muted" style={{ left: (t - start) * perSecond + 4 }}>
            {name(t)}
          </span>
        ))}
    </div>
  )
}

/** Distinct high-contrast colours for app, generic and backup tracks, indexed by track ordinal. */
const TRACK_PALETTE = [
  'var(--bx-acc)',
  '#38bdf8',
  '#a78bfa',
  '#fb7185',
  '#2dd4bf',
  '#a3e635',
  '#fbbf24',
  '#60a5fa',
  '#f472b6',
  '#34d399',
  '#c084fc',
  '#fb923c',
  '#22d3ee',
  '#facc15',
  '#818cf8',
  '#f87171',
] as const

/** The colour a track is read by everywhere: its lane, its name and its mixer strip. */
export function trackColor(track: AudioTrack | undefined, index: number): string {
  switch (track?.role) {
    case 'microphone': return 'var(--bx-ok)'
    case 'desktop': return 'var(--bx-warn)'
    default: return TRACK_PALETTE[index % TRACK_PALETTE.length]
  }
}

/** One block's sound on one lane: a column every 4 px, bottom-anchored. */
function Wave({ values, from, to, seconds, pixels, gain, scale, color }: {
  values: number[]
  from: number
  to: number
  seconds: number
  pixels: number
  gain: number
  scale: number
  color: string
}) {
  // One stretched path, its columns in powers of two: a zoom frame rarely rebuilds it, and a close zoom adds no
  // columns past the peaks the block has.
  const [first, last] = peakRange(from, to - from, seconds, values.length)
  const count = Math.max(1, Math.min(last - first, 2 ** Math.ceil(Math.log2(columnsIn(pixels, 4)))))
  const path = useMemo(() => {
    return columnsOf(values.slice(first, last), count, scale).map((v, i) => {
      const height = Math.max(0.04, v) * 92
      return `M${i * 4} ${100 - height}h3v${height}h-3z`
    }).join('')
  }, [values, first, last, count, scale])
  return (
    <svg aria-hidden="true" viewBox={`0 0 ${count * 4} 100`} preserveAspectRatio="none" className="absolute inset-0 h-full w-full" style={{ color, transform: `scaleY(${Math.min(2, gain)})`, transformOrigin: 'bottom' }}>
      <path d={path} fill="currentColor" />
    </svg>
  )
}

/** A block's picture: the clip's one thumbnail, repeated along it. */
function Frames({ file }: { file: string }) {
  const url = useClipThumbnail(file)
  return <div className="pointer-events-none absolute inset-0" style={url ? { backgroundImage: `url("${url}")`, backgroundSize: 'auto 100%', backgroundRepeat: 'repeat-x' } : undefined} />
}

type Drag =
  | { mode: 'seek' }
  | { mode: 'source' }
  | { mode: 'edge'; of: string; edge: 'in' | 'out'; part: number; x: number; perPixel: number; snapshot: Part[]; to?: number }
  | { mode: 'slip'; of: string; part: number; x: number; perPixel: number; snapshot: Part[]; to?: number }
  | { mode: 'move'; block: number; x: number; at: number; moved: boolean; slot: number }

/** The block in the pointer's hand. */
function Ghost({ file, name, length, hold }: { file: string; name: string; length: number; hold: (element: HTMLDivElement | null) => void }) {
  const url = useClipThumbnail(file)
  return createPortal(
    <div ref={hold} className="editor-ghost">
      <div className="aspect-video w-full bg-canvas bg-cover bg-center" style={url ? { backgroundImage: `url("${url}")` } : undefined} />
      <div className="flex items-baseline justify-between gap-2 px-2 py-1">
        <b className="truncate text-[12px] text-ink">{simpleTitle(name)}</b>
        <span className="num text-[12px] text-accent">{duration(length)}</span>
      </div>
    </div>,
    document.body,
  )
}

/** An element's width, followed. */
function useWidth() {
  const ref = useRef<HTMLDivElement>(null)
  const [width, setWidth] = useState(0)
  useEffect(() => {
    const element = ref.current
    if (!element) return
    setWidth(element.clientWidth)
    const observer = new ResizeObserver(([entry]) => setWidth(entry.contentRect.width))
    observer.observe(element)
    return () => observer.disconnect()
  }, [])
  return [ref, width] as const
}

/** A playhead over the lanes beside it. */
function Head({ ratio }: { ratio: number }) {
  if (ratio < -1e-6 || ratio > 1 + 1e-6) return null
  return (
    <div aria-hidden="true" className="pointer-events-none absolute inset-y-0 z-30 -ml-px w-[2px] bg-ink" style={{ left: `calc(${GUTTER}px + (100% - ${GUTTER}px) * ${ratio})` }}>
      <span className="absolute -left-[4px] top-0 h-[8px] w-[10px] bg-ink" />
    </div>
  )
}

export function Timeline({ clips, active, part, time, sourceTime, view, probes, gainsOf, failedSound, selectedTrack, flash, keyframes, onView, onSeek, onSeekSource, onSelect, onSelectPart, onEdge, onSlip, onMove, onMenu, onDrag, onPeek, onSelectTrack, onTransition, music, onMusic, onPickMusic }: {
  clips: SequenceClip[]
  /** The clip under the playhead, and its selected part. */
  active: number
  part: number
  /** Seconds into the sequence. */
  time: number
  /** The playhead in the active clip's own seconds, as is `view`: the trim lane and the sound lanes read the whole file. */
  sourceTime: number
  view: TimelineView
  /** What has been read of each file, by path. */
  probes: ReadonlyMap<string, MediaProbe>
  /** Each track's level as it is heard, by the file's own ordinal. */
  gainsOf: (clip: SequenceClip) => number[]
  /** Files whose sound could not be read. */
  failedSound: ReadonlySet<string>
  selectedTrack: number | null
  flash: { at: number; id: number } | null
  /** The active clip's keyframes, where Alt snaps an end. */
  keyframes?: number[]
  onView: (view: TimelineView) => void
  onSeek: (t: number) => void
  onSeekSource: (t: number) => void
  onSelect: (clip: number, part: number, t: number) => void
  onSelectPart: (part: number) => void
  /** The active clip's part, in source time. */
  onEdge: (part: number, edge: 'in' | 'out', t: number) => void
  onSlip: (part: number, from: number) => void
  /** A block, counted along the sequence, moved to another place. */
  onMove: (from: number, to: number) => void
  onMenu: (clip: number, part: number, x: number, y: number) => void
  onDrag: (on: boolean) => void
  /** Shows a second of the active clip while one of its ends is dragged. */
  onPeek: (t: number) => void
  onSelectTrack: (index: number) => void
  /** Cycles how the sequence arrives at a clip. */
  onTransition: (clip: number) => void
  music: { path: string; volume: number } | null
  onMusic: (music: { path: string; volume: number } | null) => void
  onPickMusic: () => void
}) {
  const [axis, width] = useWidth()
  const [sourceAxis, sourceWidth] = useWidth()

  // While a grip is dragged the trim lane draws its own copy of the parts, and the one edit is made on release:
  // nothing else moves under the pointer.
  const drag = useRef<Drag | null>(null)
  const [held, setHeld] = useState<{ parts: Part[]; part: number; edge: 'in' | 'out' | null } | null>(null)
  const [carry, setCarry] = useState<{ from: number; slot: number } | null>(null)
  const root = useRef<HTMLDivElement>(null)
  const pointer = useRef({ x: 0, y: 0 })
  const ghost = useRef<HTMLDivElement | null>(null)
  const follow = () => {
    if (ghost.current) ghost.current.style.transform = `translate(${pointer.current.x + 14}px, ${pointer.current.y + 14}px)`
  }

  const total = Math.max(0.001, sequenceLength(clips))
  const blocks = blocksOf(clips)
  // Where each block is drawn. While one is carried the others stand as they would after the drop.
  const order = blocks.map((_, i) => i)
  if (carry) order.splice(carry.slot, 0, ...order.splice(carry.from, 1))
  const starts: number[] = []
  if (carry) order.reduce((start, i) => { starts[i] = start; return start + blocks[i].length }, 0)
  const startOf = (i: number) => (carry ? starts[i] : blocks[i].start)
  const place = (i: number) => ({ left: `${(startOf(i) / total) * 100}%`, width: `${(blocks[i].length / total) * 100}%` })
  const perSecond = width / total
  const seconds = (clientX: number) => {
    const rect = axis.current!.getBoundingClientRect()
    return Math.min(1, Math.max(0, (clientX - rect.left) / Math.max(1, rect.width))) * total
  }
  const sourceSeconds = (clientX: number) => {
    const rect = sourceAxis.current!.getBoundingClientRect()
    return timeAtRatio((clientX - rect.left) / Math.max(1, rect.width), view)
  }

  const clip = clips[active]
  const length = clip?.duration ?? 0
  const parts = held?.parts ?? clip?.parts ?? []
  const pct = (t: number) => `${ratioAtTime(t, view) * 100}%`
  const span = (from: number, to: number) => ({ left: pct(from), width: `${((to - from) / view.span) * 100}%` })
  // What the clip's cut throws away: the stretches between the kept parts.
  const cut = parts.map(([from], i): Part => [i ? parts[i - 1][1] : 0, from]).concat([[parts[parts.length - 1]?.[1] ?? 0, length]]).filter(([from, to]) => to - from > 0.001)

  const rows = clip ? audibleRows(clip.audio, audioLayout(clip.audio), playsAsRecorded(clip)) : []
  const rowKey = rows.map((row) => row.index).join(',')
  // Every lane is read against one loudness, so a quiet microphone is not drawn as tall as a loud game.
  const scale = useMemo(
    () => sharedScale(clips.flatMap((entry) => rowKey.split(',').map((index) => probes.get(entry.path)?.peaks?.[Number(index)]).filter((lane): lane is number[] => !!lane))),
    [clips, probes, rowKey],
  )

  // The pointer is held by the whole timeline: a block scrolled out of view unmounts, the timeline does not.
  const capture = (event: React.PointerEvent, next: Drag) => {
    event.stopPropagation()
    root.current!.setPointerCapture(event.pointerId)
    drag.current = next
    pointer.current = { x: event.clientX, y: event.clientY }
  }
  const aim = () => {
    const d = drag.current
    if (d?.mode !== 'move' || !d.moved) return
    const to = dropSlot(blocks.map((block) => block.length), d.block, seconds(pointer.current.x))
    if (to === d.slot && carry) return
    d.slot = to
    setCarry({ from: d.block, slot: to })
  }
  // Lets go of the drag in hand without making its edit.
  const abandon = () => {
    const d = drag.current
    drag.current = null
    setHeld(null)
    setCarry(null)
    if ((d?.mode === 'edge' || d?.mode === 'slip') && d.to !== undefined) onDrag(false)
  }
  const abandonRef = useRef(abandon)
  abandonRef.current = abandon
  // Escape puts a carried block or a dragged end back.
  const inHand = carry !== null || held !== null
  useEffect(() => {
    if (!inHand) return
    const cancel = (event: KeyboardEvent) => {
      if (event.key !== 'Escape') return
      event.preventDefault()
      event.stopImmediatePropagation()
      abandonRef.current()
    }
    window.addEventListener('keydown', cancel, true)
    return () => window.removeEventListener('keydown', cancel, true)
  }, [inHand])
  const edgeValue = (d: Extract<Drag, { mode: 'edge' }>, clientX: number, snap: boolean) => {
    const [from, to] = d.snapshot[d.part]
    const t = (d.edge === 'in' ? from : to) + (clientX - d.x) * d.perPixel
    return snap && keyframes && sourceWidth > 0 ? snapToKeyframe(t, keyframes, 6 * d.perPixel) : t
  }
  const onPointerMove = (event: React.PointerEvent) => {
    const d = drag.current
    if (!d) return
    if (d.mode === 'seek') return onSeek(seconds(event.clientX))
    if (d.mode === 'source') return onSeekSource(sourceSeconds(event.clientX))
    if (d.mode === 'move') {
      pointer.current = { x: event.clientX, y: event.clientY }
      if (!d.moved && Math.abs(event.clientX - d.x) < 6) return
      d.moved = true
      follow()
      return aim()
    }
    // The preview moved on to another clip since the press: these parts are not that clip's.
    if (d.of !== clip?.id) return abandon()
    if (d.to === undefined) {
      if (Math.abs(event.clientX - d.x) < 2) return
      onDrag(true)
    }
    if (d.mode === 'edge') {
      d.to = edgeValue(d, event.clientX, event.altKey)
      const next = moveEdge(d.snapshot, d.part, d.edge, d.to, length)
      setHeld({ parts: next, part: d.part, edge: d.edge })
      onPeek(next[d.part][d.edge === 'in' ? 0 : 1])
    } else {
      d.to = d.snapshot[d.part][0] + (event.clientX - d.x) * d.perPixel
      const next = movePart(d.snapshot, d.part, d.to - d.snapshot[d.part][0], length)
      setHeld({ parts: next, part: d.part, edge: null })
      onPeek(next[d.part][0])
    }
  }
  const onPointerUp = () => {
    const d = drag.current
    drag.current = null
    if (!d) return
    setHeld(null)
    setCarry(null)
    if (d.mode === 'edge' || d.mode === 'slip') {
      if (d.to === undefined) return
      onDrag(false)
      if (d.of !== clip?.id) return
      if (d.mode === 'edge') onEdge(d.part, d.edge, d.to)
      else onSlip(d.part, d.to)
    } else if (d.mode === 'move') {
      // A press that never moved is a click: it selects the block and puts the playhead there.
      const block = blocks[d.block]
      if (!d.moved) onSelect(block.clip, block.part, d.at)
      else if (d.slot !== d.block) onMove(d.block, d.slot)
    }
  }

  // A focused grip takes the arrows (a second, ten with Shift), so a trim can be made without a pointer.
  const nudge = (event: React.KeyboardEvent, index: number, edge: 'in' | 'out', current: number) => {
    if (event.altKey || event.ctrlKey || event.metaKey) return
    const step = event.shiftKey ? 10 : 1
    const target = event.key === 'ArrowLeft' ? current - step : event.key === 'ArrowRight' ? current + step : null
    if (target === null) return
    event.preventDefault()
    event.stopPropagation()
    onSelectPart(index)
    onEdge(index, edge, target)
  }

  const row = (label: ReactNode, lane: ReactNode, className: string) => (
    <div className={clsx('flex shrink-0 gap-2', className)}>
      <div className="shrink-0 bg-canvas" style={{ width: GUTTER - 8 }}>{label}</div>
      <div className="relative min-w-0 flex-1 overflow-hidden bg-canvas">{lane}</div>
    </div>
  )
  const name = (text: string) => <div className="flex h-full items-center border-l-2 border-ink pl-2 text-[12px] font-bold text-ink">{text}</div>
  const ruler = (label: string, ref: Ref<HTMLDivElement>, mode: 'seek' | 'source', marks: ReactNode) => (
    <div className="flex h-5 shrink-0 gap-2">
      <div className="flex shrink-0 items-center pl-2 text-[11px] text-muted" style={{ width: GUTTER - 8 }}>{label}</div>
      <div
        ref={ref}
        className="relative min-w-0 flex-1 cursor-ew-resize overflow-hidden"
        onPointerDown={(event) => {
          if (event.button !== 0) return
          capture(event, { mode })
          if (mode === 'seek') onSeek(seconds(event.clientX))
          else onSeekSource(sourceSeconds(event.clientX))
        }}
      >
        {marks}
      </div>
    </div>
  )
  const lifted = carry ? blocks[carry.from] : null

  return (
    <div
      ref={root}
      className={clsx('flex min-h-0 flex-1 select-none flex-col gap-1', carry && 'is-carrying')}
      onPointerMove={onPointerMove}
      onPointerUp={onPointerUp}
      onPointerCancel={abandon}
    >
      {/* The order: every kept part end to end. A block is dragged to any place. */}
      <div className="relative flex shrink-0 flex-col gap-1">
        {ruler('', axis, 'seek', <RulerMarks start={0} span={total} width={width} />)}
        {row(
          name(tr('Sequence')),
          <>
            {blocks.map((block, i) => {
              const entry = clips[block.clip]
              const here = block.clip === active
              const chosen = here && block.part === part
              const pixels = block.length * perSecond
              if (carry?.from === i) return <div key={`${entry.id}-${block.part}`} aria-hidden="true" className="editor-block editor-gap" style={place(i)}>{tr('Drop here')}</div>
              return (
                <div
                  key={`${entry.id}-${block.part}`}
                  role="button"
                  tabIndex={0}
                  aria-label={entry.parts.length > 1 ? trf('Clip {clip}, part {part}: {name}', { clip: block.clip + 1, part: block.part + 1, name: entry.name }) : trf('Clip {clip}: {name}', { clip: block.clip + 1, name: entry.name })}
                  title={carry ? undefined : trf('{name} · {n} · drag to move', { name: entry.name, n: duration(block.length) })}
                  className="editor-block cursor-grab px-[2px]"
                  style={place(i)}
                  onPointerDown={(event) => {
                    if (event.button !== 0) return
                    event.preventDefault()
                    capture(event, { mode: 'move', block: i, x: event.clientX, at: seconds(event.clientX), moved: false, slot: i })
                  }}
                  onKeyDown={(event) => {
                    if (event.key !== 'Enter') return
                    onSelect(block.clip, block.part, block.start)
                  }}
                  onContextMenu={(event) => {
                    event.preventDefault()
                    onSelect(block.clip, block.part, seconds(event.clientX))
                    onMenu(block.clip, block.part, event.clientX, event.clientY)
                  }}
                >
                  <div className={clsx('editor-card', here && 'is-here', chosen && 'is-chosen')}>
                    <div className="editor-card-head">
                      {pixels >= 20 && <b>{block.clip + 1}</b>}
                      {pixels >= 90 && <span className="truncate">{simpleTitle(entry.name)}</span>}
                      {pixels >= 150 && <span className="num ml-auto">{duration(block.length)}{entry.speed !== 1 && ` · ${localNumber(String(entry.speed))}×`}</span>}
                    </div>
                    <div className="relative min-h-0 flex-1"><Frames file={entry.path} /></div>
                  </div>
                </div>
              )
            })}
            {!carry && clips.slice(1).map((entry, i) => {
              const t = clipStart(clips, i + 1)
              if (perSecond * sequenceLength([clips[i]]) < 70) return null
              return (
                <button
                  key={`seam-${entry.id}`}
                  type="button"
                  aria-label={trf('Transition into clip {i}: {transition}. Change it', { i: i + 2, transition: transitionName(entry.transition) })}
                  title={tr('Transition: cut, fade through black, or flash')}
                  className={clsx('absolute bottom-1 z-20 h-[16px] -translate-x-1/2 border border-line-strong px-1 text-[10px] font-bold uppercase', entry.transition === 'cut' ? 'bg-canvas text-muted hover:text-ink' : 'bg-accent text-on-accent')}
                  style={{ left: `${(t / total) * 100}%` }}
                  onPointerDown={(event) => event.stopPropagation()}
                  onClick={() => onTransition(i + 1)}
                >
                  {transitionName(entry.transition)}
                </button>
              )
            })}
          </>,
          'h-14',
        )}
        {flash && <div key={flash.id} aria-hidden="true" className="bx-split-flash pointer-events-none absolute inset-y-0 w-[2px] bg-accent" style={{ left: `calc(${GUTTER}px + (100% - ${GUTTER}px) * ${flash.at / total})` }} />}
        {!carry && <Head ratio={time / total} />}
      </div>

      {/* The clip under the playhead, whole: what is kept is bright, what is cut stays in its place, dimmed. */}
      <div className="relative mt-1 flex min-h-0 flex-col gap-1" onDoubleClick={() => onView({ start: 0, span: length })}>
        {ruler(tr('Clip time'), sourceAxis, 'source', (
          <>
            <RulerMarks start={view.start} span={view.span} width={sourceWidth} />
            {(keyframes ?? []).filter((t) => t >= view.start && t <= view.start + view.span && view.span < 30).map((t) => (
              <span key={t} className="pointer-events-none absolute bottom-0 h-[4px] w-px bg-accent" style={{ left: pct(t) }} />
            ))}
          </>
        ))}
        {row(
          name(tr('Trim')),
          <div
            className="absolute inset-0 cursor-pointer"
            onPointerDown={(event) => {
              if (event.button !== 0) return
              capture(event, { mode: 'source' })
              onSeekSource(sourceSeconds(event.clientX))
            }}
          >
            <div className="pointer-events-none absolute inset-y-0" style={span(0, length)}>{clip && <Frames file={clip.path} />}</div>
            {cut.map(([from, to]) => <div key={from} className="editor-cut pointer-events-none absolute inset-y-0" style={span(from, to)} />)}
            {parts.map(([from, to], index) => {
              const room = from - (index ? parts[index - 1][1] : 0) > 0.001 || (index + 1 < parts.length ? parts[index + 1][0] : length) - to > 0.001
              return <div
                key={index}
                className={clsx('editor-kept absolute inset-y-0', room ? 'cursor-grab' : 'cursor-pointer', index === part && 'is-chosen')}
                style={span(from, to)}
                title={room ? tr('Drag to slide this part through the clip') : undefined}
                onPointerDown={(event) => {
                  if (event.button !== 0) return
                  event.preventDefault()
                  onSelectPart(index)
                  onSeekSource(sourceSeconds(event.clientX))
                  capture(event, room ? { mode: 'slip', of: clip!.id, part: index, x: event.clientX, perPixel: view.span / Math.max(1, sourceWidth), snapshot: clip!.parts } : { mode: 'source' })
                }}
                onContextMenu={(event) => {
                  event.preventDefault()
                  onSelectPart(index)
                  onMenu(active, index, event.clientX, event.clientY)
                }}
              />
            })}
            {parts.map(([from, to], index) =>
              (['in', 'out'] as const).map((edge) => {
                const at = edge === 'in' ? from : to
                // Never more than half the part, so a short part's two grips stay apart.
                const grip = `max(4px, min(${GRIP}px, ${((to - from) / view.span) * 50}%))`
                return (
                  <div
                    key={`${edge}-${index}`}
                    role="slider"
                    tabIndex={0}
                    aria-label={edge === 'in' ? trf('Start of part {index}', { index: index + 1 }) : trf('End of part {index}', { index: index + 1 })}
                    aria-valuemin={0}
                    aria-valuemax={length}
                    aria-valuenow={at}
                    aria-valuetext={`${at.toFixed(2)} s`}
                    className={clsx('editor-grip absolute inset-y-0 z-10 cursor-ew-resize', index === part && 'is-chosen')}
                    style={{ width: grip, left: edge === 'in' ? pct(at) : `calc(${pct(at)} - ${grip})` }}
                    onKeyDown={(event) => nudge(event, index, edge, at)}
                    onPointerDown={(event) => {
                      if (event.button !== 0) return
                      event.preventDefault()
                      onSelectPart(index)
                      capture(event, { mode: 'edge', of: clip!.id, edge, part: index, x: event.clientX, perPixel: view.span / Math.max(1, sourceWidth), snapshot: clip!.parts })
                    }}
                  />
                )
              }),
            )}
            {held?.edge && (
              <span className="num pointer-events-none absolute top-1 z-20 -translate-x-1/2 bg-ink px-1 text-[11px] font-bold text-canvas" style={{ left: `clamp(24px, ${pct(held.parts[held.part][held.edge === 'in' ? 0 : 1])}, calc(100% - 24px))` }}>
                {held.parts[held.part][held.edge === 'in' ? 0 : 1].toFixed(2)}
              </span>
            )}
          </div>,
          'h-[72px] shrink-0',
        )}

        <div className="bx-thin-scroll flex min-h-0 flex-col gap-1 overflow-y-auto">
          {rows.map((entry) => {
            const index = entry.index
            const label = trackName(entry.track, index)
            const color = trackColor(entry.track, index)
            const gain = clip ? gainsOf(clip)[index] ?? 1 : 1
            const muted = !!clip?.muted[index]
            const probe = clip ? probes.get(clip.path) : undefined
            const values = probe?.peaks?.[index]
            const unreadable = !!clip && (probe?.undecoded?.includes(index) || failedSound.has(clip.path))
            return (
              <div key={index} className="flex h-11 shrink-0 gap-2">
                <div data-lane={index + 1} className="flex shrink-0 items-center gap-1 border-l-2 bg-canvas pl-2 pr-1.5" style={{ width: GUTTER - 8, borderColor: color }}>
                  <button type="button" aria-label={trf('{label}. Show it in the mixer', { label })} className="flex min-w-0 flex-1 text-left" onClick={() => onSelectTrack(index)}>
                    <span title={label} className={clsx('truncate text-[12px] font-bold', muted ? 'text-warn' : selectedTrack === index ? 'text-accent' : 'text-ink')}>{label}</span>
                  </button>
                  <span className={clsx('num shrink-0 text-[11px]', muted ? 'text-warn' : 'text-muted')}>{muted ? tr('off') : Math.round((clip?.volumes[index] ?? 1) * 100)}</span>
                </div>
                <div
                  className="editor-lane relative min-w-0 flex-1 cursor-pointer overflow-hidden bg-canvas"
                  onPointerDown={(event) => {
                    if (event.button !== 0) return
                    capture(event, { mode: 'source' })
                    onSeekSource(sourceSeconds(event.clientX))
                  }}
                >
                  {values && !unreadable && clip
                    ? <Wave values={values} from={view.start} to={view.start + view.span} seconds={length} pixels={sourceWidth} gain={gain} scale={scale} color={gain === 0 ? 'var(--bx-muted)' : color} />
                    : <span className={clsx('absolute left-1 top-1/2 -translate-y-1/2 whitespace-nowrap text-[11px]', unreadable ? 'text-warn' : 'text-faint')}>{unreadable ? tr('Sound could not be read') : clip && index < clip.audio.length ? tr('Reading sound') : tr('No sound')}</span>}
                  {cut.map(([from, to]) => <div key={from} className="editor-cut pointer-events-none absolute inset-y-0" style={span(from, to)} />)}
                  {gain === 0 && <span className="sr-only">{tr('Muted')}</span>}
                </div>
              </div>
            )
          })}
        </div>
        <Head ratio={ratioAtTime(sourceTime, view)} />
      </div>

      <div className="flex h-7 shrink-0 gap-2">
        <div className="flex shrink-0 items-center border-l-2 border-muted bg-canvas pl-2 text-[12px] font-bold text-ink" style={{ width: GUTTER - 8 }}>{tr('Music')}</div>
        <div className="flex min-w-0 flex-1 items-center gap-2 bg-canvas px-2">
          {music ? (
            <>
              <span className="min-w-0 flex-1 truncate text-[12px] text-ink" title={music.path}>{fileName(music.path)}</span>
              <Slider label={tr('Music level')} value={Math.round(music.volume * 100)} min={0} max={100} step={5} onCommit={(value) => onMusic({ ...music, volume: value / 100 })} className="w-[120px]" />
              <span className="num w-8 text-right text-[11px] text-muted">{Math.round(music.volume * 100)}</span>
              <button type="button" className="editor-tool !h-6" aria-label={tr('Remove the music')} onClick={() => onMusic(null)}>{tr('Remove')}</button>
            </>
          ) : (
            <button type="button" className="editor-tool !h-6" title={tr('One song under the whole video')} onClick={onPickMusic}>{tr('+ Add a music file')}</button>
          )}
        </div>
      </div>

      {lifted && <Ghost file={clips[lifted.clip].path} name={clips[lifted.clip].name} length={lifted.length} hold={(element) => { ghost.current = element; follow() }} />}
    </div>
  )
}

/** What the editor's wheel, keys and follow need of the zoom. */
export interface ZoomHandle {
  /** Eases toward a narrower (below 1) or wider span around `anchor`. */
  wheel: (factor: number, anchor: number) => void
  step: (direction: 1 | -1) => void
  fit: () => void
  span: () => number
}

/** The toolbar and the timeline with the clip zoom they share. It is held here so a zoom frame draws only these. */
export function ZoomedTimeline({ handle, tools, ...timeline }: Omit<Parameters<typeof Timeline>[0], 'view' | 'onView'> & {
  handle: Ref<ZoomHandle>
  /** The toolbar's buttons, left of the zoom. */
  tools: ReactNode
}) {
  const clip = timeline.clips[timeline.active]
  const total = Math.max(0.001, clip?.duration ?? 0)
  const at = timeline.sourceTime
  const of = `${clip?.id}|${total}`
  const [state, setView] = useState<TimelineView & { of?: string }>({ start: 0, span: total, of })
  // Another clip under the playhead, or its file rewritten, starts whole.
  const view = state.of === of ? state : { start: 0, span: total }
  const set = (next: TimelineView) => setView({ ...next, of })
  // A zoomed lane follows the playhead: scrubbing or playing past its edge pans it along.
  useEffect(() => {
    if (view.span >= total - 1e-6 || (at >= view.start - 1e-6 && at <= view.start + view.span + 1e-6)) return
    set(clampView({ start: at < view.start ? at - view.span * 0.1 : at - view.span * 0.9, span: view.span }, total))
  }, [at, total]) // eslint-disable-line react-hooks/exhaustive-deps -- follows the playhead, not the view's own moves

  // J7: the wheel's zoom steps are a goal the view eases toward (fast token, a frame-rate exponential), so a burst of notches reads as one
  // smooth zoom instead of jumps. Reduced motion jumps.
  const viewRef = useRef<TimelineView>(view)
  viewRef.current = view
  const setRef = useRef(set)
  setRef.current = set
  const goal = useRef<TimelineView | null>(null)
  const frame = useRef(0)
  const glide = (factor: number, anchor: number) => {
    goal.current = zoomView(goal.current ?? viewRef.current, total, anchor, factor)
    if (window.matchMedia('(prefers-reduced-motion: reduce)').matches) {
      set(goal.current)
      goal.current = null
      return
    }
    if (frame.current) return
    let last = performance.now()
    const step = (now: number) => {
      const target = goal.current
      if (!target) { frame.current = 0; return }
      const k = 1 - Math.exp(-((now - last) / 1000) * 32)
      last = now
      const live = viewRef.current
      const done = Math.abs(target.span - live.span) < target.span * 0.004 && Math.abs(target.start - live.start) < target.span * 0.004
      viewRef.current = done ? target : { start: live.start + (target.start - live.start) * k, span: live.span + (target.span - live.span) * k }
      setRef.current(viewRef.current)
      if (done) { goal.current = null; frame.current = 0; return }
      frame.current = requestAnimationFrame(step)
    }
    frame.current = requestAnimationFrame(step)
  }
  useEffect(() => { goal.current = null }, [of])
  useEffect(() => () => {
    if (frame.current) cancelAnimationFrame(frame.current)
    frame.current = 0
  }, [])

  // The toolbar's zoom reads and writes the view, around the playhead when it is on screen.
  const zoom = zoomOfSpan(view.span, total)
  const setZoom = (level: number) => {
    const anchor = at >= view.start && at <= view.start + view.span ? at : view.start + view.span / 2
    set(viewAtSpan(view, total, anchor, spanOfZoom(level, total)))
  }
  useImperativeHandle(handle, () => ({
    wheel: glide,
    step: (direction) => setZoom(Math.min(1, Math.max(0, zoom + direction * 0.15))),
    fit: () => set({ start: 0, span: total }),
    span: () => viewRef.current.span,
  }))

  return (
    <>
      <div className="editor-toolbar flex h-8 shrink-0 items-center gap-1.5">
        {tools}
        <span className="ml-3 mr-2 text-[11px] text-muted">{tr('Zoom')}</span>
        <Slider label={tr('Clip zoom')} value={Math.round(zoom * 100)} min={0} max={100} step={1} onChange={(value) => setZoom(value / 100)} onCommit={(value) => setZoom(value / 100)} className="w-[140px]" />
      </div>
      <Timeline {...timeline} view={view} onView={set} />
    </>
  )
}
