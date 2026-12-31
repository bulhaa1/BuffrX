// The mixer: one strip for each sound track of the active clip and one for all of them, each a fader drawn in cells
// with mute and listen-alone under it. It is the same edit the save writes; "listen alone" is preview only.

import clsx from 'clsx'
import { useEffect, useRef } from 'react'
import { Slider as AriaSlider, SliderThumb, SliderTrack } from 'react-aria-components'
import { IconButton, Spinner } from '../components/ui'
import { audioDefaults, audioLayout, audioRows, mixLockReason, trackName, wheelLevel } from '../lib/audio'
import type { SequenceClip } from '../lib/sequence'
import { trackColor } from './SequenceTimeline'
import { tr, trf } from '../lib/l10n.ts'

export type AudioPatch = Partial<Pick<SequenceClip, 'volumes' | 'muted' | 'solo' | 'master'>>

const CELLS = 20
const MAX = 200

/** A channel's level, 0..200 as the percentage the person sees. The wheel belongs to the fader, never the page. */
function Fader({ name, track, value, off, onChange, onReset }: {
  name: string
  track?: number
  value: number
  /** Drawn grey: the level is kept, but nothing of this channel is heard. */
  off: boolean
  onChange: (value: number) => void
  onReset: () => void
}) {
  const area = useRef<HTMLDivElement>(null)
  const carried = useRef(0)
  const shown = useRef(value)
  shown.current = value
  const write = useRef(onChange)
  write.current = onChange
  useEffect(() => {
    const element = area.current
    if (!element) return
    // A native listener: React's wheel handler is passive, where preventDefault is refused.
    const onWheel = (event: WheelEvent) => {
      if (!event.deltaY || event.ctrlKey || event.metaKey || Math.abs(event.deltaX) > Math.abs(event.deltaY)) return
      const next = wheelLevel(shown.current, carried.current, event.deltaY, event.deltaMode)
      carried.current = next.carried
      event.preventDefault()
      event.stopPropagation()
      if (next.value === shown.current) return
      shown.current = next.value
      write.current(next.value)
    }
    element.addEventListener('wheel', onWheel, { passive: false })
    return () => element.removeEventListener('wheel', onWheel)
  }, [])
  return (
    <div ref={area} data-audio-track={track} className="flex min-h-0 w-full flex-1 justify-center" onDoubleClick={onReset} title={trf('Volume of {name}: drag or scroll, double-click to reset', { name })}>
      <AriaSlider
        aria-label={trf('Volume of {name}', { name })}
        orientation="vertical"
        value={value}
        minValue={0}
        maxValue={MAX}
        step={5}
        onChange={(next) => onChange(next as number)}
        className="h-full w-9"
      >
        <SliderTrack className="relative h-full w-full cursor-pointer">
          <div aria-hidden="true" className="flex h-full w-full flex-col-reverse gap-[2px]">
            {Array.from({ length: CELLS }, (_, i) => {
              const top = ((i + 1) * MAX) / CELLS
              return <span key={i} className={clsx('min-h-0 flex-1', top > value ? 'bg-canvas' : off ? 'bg-line' : top > 170 ? 'bg-danger' : top > 120 ? 'bg-warn' : 'bg-ok')} />
            })}
          </div>
          <SliderThumb className="left-1/2 h-[3px] w-full bg-ink data-[focus-visible]:outline data-[focus-visible]:outline-2 data-[focus-visible]:outline-offset-2 data-[focus-visible]:outline-accent" />
        </SliderTrack>
      </AriaSlider>
    </div>
  )
}

function Key({ label, title, pressed, tone, onPress, children }: { label: string; title: string; pressed: boolean; tone: 'warn' | 'accent'; onPress: () => void; children: string }) {
  return (
    <button
      type="button"
      aria-label={label}
      aria-pressed={pressed}
      title={title}
      onClick={onPress}
      className={clsx('h-5 w-[22px] text-[11px] font-bold', pressed ? (tone === 'warn' ? 'bg-warn text-canvas' : 'bg-accent text-on-accent') : 'text-muted hover:bg-raised hover:text-ink')}
    >
      {children}
    </button>
  )
}

export function Mixer({ clip, title, preparing, audioEdit, selectedTrack, onSelectTrack, problem, onRetry, at, count, onClip }: {
  clip: SequenceClip
  /** Which clip the strips belong to, as the pane names it. */
  title: string
  preparing: boolean
  audioEdit: (patch: AudioPatch, coalesce?: string) => void
  selectedTrack: number | null
  onSelectTrack: (index: number) => void
  /** Why the preview is not playing what will be saved; empty when it is. */
  problem: string
  onRetry: (() => void) | null
  /** The shown clip's place among `count`; the arrows go to another without a click in the timeline. */
  at: number
  count: number
  onClip: (index: number) => void
}) {
  const layout = audioLayout(clip.audio)
  const rows = audioRows(clip.audio, layout)
  const strips = rows.filter((row) => row.kind === 'source' || row.kind === 'isolated')
  const locked = rows.filter((row) => row.kind === 'locked')
  const selectedStrip = useRef<HTMLDivElement>(null)
  useEffect(() => {
    const element = selectedStrip.current
    if (!element || typeof element.scrollIntoView !== 'function') return
    element.scrollIntoView({ block: 'nearest', inline: 'nearest' })
  }, [selectedTrack])
  const reason = mixLockReason(layout)
  const defaults = audioDefaults(clip.audio)
  const changed = Math.abs(clip.master - defaults.master) > 0.005 || clip.audio.some((_, i) =>
    Math.abs((clip.volumes[i] ?? 1) - defaults.volumes[i]) > 0.005 || !!clip.muted[i] !== defaults.muted[i] || !!clip.solo[i] !== defaults.solo[i])
  const flip = (list: boolean[], index: number) => list.map((on, i) => (i === index ? !on : on))
  const listening = strips.some(({ index }) => clip.solo[index])
  return (
    <aside className="pane area-mixer flex min-h-0 flex-col">
      <h3 className="pane-title">{tr('mixer')}</h3>
      <span className="pane-title !left-auto right-[10px]">{preparing ? tr('preparing') : title}</span>
      {count > 1 && (
        <div className="flex shrink-0 items-center justify-between gap-1 px-2 pt-3" title={clip.name}>
          <IconButton icon="chevronLeft" label={tr('Previous clip')} isDisabled={at <= 0} onPress={() => onClip(at - 1)} />
          <span className="num text-[12px] font-bold text-ink">{at + 1} / {count}</span>
          <IconButton icon="chevronRight" label={tr('Next clip')} isDisabled={at >= count - 1} onPress={() => onClip(at + 1)} />
        </div>
      )}
      {rows.length === 0 ? (
        <p className="p-4 text-[12px] text-muted">{clip.path ? tr('No sound in this clip.') : tr('Add a clip.')}</p>
      ) : locked.length > 0 ? (
        <p className="p-4 text-[12px] leading-relaxed text-muted" title={reason}>{tr('Levels are locked for this file. It plays and saves as recorded.')}</p>
      ) : (
        <div className="flex min-h-0 flex-1 gap-1 px-2 pb-2 pt-3">
          <div className="bx-thin-scroll flex min-h-0 min-w-0 flex-1 gap-1 overflow-x-auto">
            {strips.map(({ track, index, kind }) => {
              const name = trackName(track, index)
              const muted = !!clip.muted[index]
              const solo = !!clip.solo[index]
              const level = Math.round((clip.volumes[index] ?? 1) * 100)
              return (
                <div key={track.index} ref={selectedTrack === index ? selectedStrip : undefined} className={clsx('flex min-h-0 min-w-[58px] flex-1 flex-col items-center gap-1.5', selectedTrack === index && 'bg-raised')} onPointerDown={() => onSelectTrack(index)}>
                  <span className={clsx('num text-[13px] font-bold', muted ? 'text-warn' : 'text-ink')}>{level}</span>
                  <Fader
                    name={name}
                    track={index}
                    value={level}
                    off={muted || (listening && !solo)}
                    onChange={(value) => audioEdit({ volumes: clip.volumes.map((x, i) => (i === index ? value / 100 : x)) }, `volume-${index}`)}
                    onReset={() => audioEdit({
                      volumes: clip.volumes.map((x, i) => (i === index ? defaults.volumes[i] ?? 1 : x)),
                      muted: clip.muted.map((x, i) => (i === index ? !!defaults.muted[i] : x)),
                      solo: clip.solo.map((x, i) => (i === index ? !!defaults.solo[i] : x)),
                    })}
                  />
                  <span className="flex max-w-full items-center gap-1" title={kind === 'isolated' ? trf('{name}: separate only, saved on its own track. Listen alone to hear it.', { name }) : name}>
                    <span aria-hidden="true" className="h-[7px] w-[7px] shrink-0" style={{ background: trackColor(track, index) }} />
                    <span className="truncate text-[11px] font-bold text-ink">{name}</span>
                  </span>
                  <span className="flex gap-0.5">
                    <Key label={trf('Mute {name}', { name })} title={muted ? trf('Unmute {name}: preview and saved file', { name }) : trf('Mute {name}: preview and saved file', { name })} pressed={muted} tone="warn" onPress={() => audioEdit({ muted: flip(clip.muted, index) })}>M</Key>
                    {(strips.length > 1 || kind === 'isolated') && (
                      <Key label={trf('Listen alone to {name}', { name })} title={solo ? trf('Stop listening alone to {name} (preview only)', { name }) : trf('Listen alone to {name} (preview only)', { name })} pressed={solo} tone="accent" onPress={() => audioEdit({ solo: flip(clip.solo, index) })}>S</Key>
                    )}
                  </span>
                </div>
              )
            })}
          </div>
          {strips.length > 1 && (
            <div className="flex min-h-0 min-w-[58px] shrink-0 flex-col items-center gap-1.5 border-l border-line">
              <span className="num text-[13px] font-bold text-ink">{Math.round((clip.master ?? 1) * 100)}</span>
              <Fader
                name={tr('All tracks')}
                value={Math.round((clip.master ?? 1) * 100)}
                off={false}
                onChange={(value) => audioEdit({ master: value / 100 }, 'master')}
                onReset={() => audioEdit({ master: defaults.master })}
              />
              <span className="text-[11px] font-bold text-ink">{tr('All')}</span>
              <button type="button" title={tr('Reset every level, mute and listen alone')} disabled={!changed} className="h-5 text-[11px] text-muted hover:text-ink disabled:opacity-35" onClick={() => audioEdit({ volumes: defaults.volumes, muted: defaults.muted, solo: defaults.solo, master: defaults.master })}>{tr('Reset')}</button>
            </div>
          )}
        </div>
      )}
      {preparing && <div className="absolute left-2 top-2"><Spinner size={10} /></div>}
      {listening && (
        <button type="button" className="shrink-0 bg-accent px-2 py-1 text-[11px] font-bold text-on-accent" title={tr('Listening alone is for the preview only; it is never saved')} onClick={() => audioEdit({ solo: clip.solo.map(() => false) })}>
          {tr('Preview only · clear')}
        </button>
      )}
      {problem && (
        <div className="shrink-0 border-t border-line px-2 py-1 text-[11px] leading-snug text-warn" title={problem}>
          <span>{tr('Preview is not playing your mix.')}</span>
          {onRetry && <button type="button" className="ml-2 font-bold text-ink underline" onClick={onRetry}>{tr('Try again')}</button>}
        </div>
      )}
    </aside>
  )
}
