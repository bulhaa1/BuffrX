// The sequence editor, all of it on one screen: the picture under the playhead, the clips' own settings beside it, and
// across the bottom the one timeline with its mixer. Playback runs from one clip into the next; the export is one job.
// With no clip in the edit the same panes stand empty, and the picture area is the drop target.

import clsx from 'clsx'
import { memo, useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { createPortal, flushSync } from 'react-dom'
import { Icon } from '../components/icons'
import { Button, ContextMenu, DialogBox, IconButton, Segmented, Spinner, Tabs } from '../components/ui'
import { engine, type MediaItem } from '../lib/api'
import { audibleRows, audioLayout, audioRows, isolatedTracks, joinSoundProblem, mixIsDerived, monitorGains, monitorMode } from '../lib/audio'
import { mediaUrl, onShell, shell, transport } from '../lib/bridge'
import { unknownVideoColor } from '../lib/convert'
import { trimTimelineAt } from '../lib/editor_timeline'
import { canShareSaved, shareThenLeave } from '../lib/editor-share'
import { duration, fileName, stem } from '../lib/format'
import { copyFolder, exportFileName, inFolder } from '../lib/filename'
import { isLinux, pathKey, trashText } from '../lib/platform'
import { switchFullscreen } from '../lib/window'
import { mediaWork } from '../lib/media'
import type { MediaProbe } from '../lib/media_queue'
import { displaySource, holdInSpan, inSpan, lastShownSource, needsSeek, partSpan, playbackStep, playerSlot, preloadTime, previewClock, restartAt, slotClipIndex, spanAt, spanSource, stillWatch } from '../lib/playback'
import { hdrExportPlan, jobDynamicRange, type HdrExportChoice } from '../lib/hdr-export'
import { estimateBytes, exportShape, exportSize } from '../lib/export_size'
import { loadExportDefaults, saveExportDefaults } from '../lib/preferences'
import { moveEdge, movePart, partAt, partUnder, playbackJump, remove, sameParts, split, SHORTEST, type Part } from '../lib/segments'
import {
  blocksOf,
  exportInputs,
  fadesOf,
  moveBlock,
  clipOutputLength,
  clipVideoColor,
  newClip,
  sameCrop,
  scaleCrop,
  clipStart,
  locate,
  outputOffsetOfSource,
  playsAsRecorded,
  sequenceLength,
  type SequenceClip,
  type Transition,
  startOver,
} from '../lib/sequence'
import { hasColor, isPlain } from '../lib/look'
import type { Sequence } from '../lib/useSequence'
import { LookCanvas } from './LookCanvas'
import { attempt, saveToast, toast } from '../lib/store'
import { editorAction, type EditorAction } from '../lib/editor_keys'
import { editorHints } from '../lib/gamepad'
import {
  ASPECTS,
  CropOverlay,
  blobBase64,
  centredCrop,
  loadDetails,
  uniquePath,
  useFitted,
  useTrackMix,
  type MediaDetails, keepKeys, releaseTab
} from './editor-parts'
import { EmptyStage, Transport } from './editor-panels'
import { ColorTab, EditTab, EffectsTab, ExportTab, NothingToEdit, type LookPatch, type MakeFor, type Scope } from './inspector-tabs'
import { Mixer, type AudioPatch } from './Mixer'
import { ShortcutsDialog } from './ShortcutsDialog'
import { GUTTER, ZoomedTimeline, type ZoomHandle } from './SequenceTimeline'
import { tr, trf } from '../lib/l10n.ts'

/** What the panes read while the edit holds no clip: a clip with nothing in it. */
const EMPTY_CLIP: SequenceClip = newClip({ path: '', name: '', duration: 0, width: 0, height: 0, fps: 0, bytes: 0, audio: [] })

/** Said when the clips cannot be joined as they are: the engine refuses a join of unlike sound. */
const TRACK_MISMATCH = tr('These clips do not have the same sound tracks. A join needs every clip to match, so remove one.')
/** Said when equal track counts still disagree on what the first stream means (a mix, or an import). */
const SOUND_KIND_MISMATCH = tr('These clips hold their sound differently: one starts with a full mix and the other has only separate tracks. Export the clips separately, or join clips that hold their sound the same way.')
/** Said when separate-only tracks sit at different stream ordinals in clips being joined. */
const SOUND_ISOLATED_MISMATCH = tr('These clips place separate-only tracks at different positions. Export the clips separately, or join clips whose separate-only tracks line up.')

/** The details a player that holds no clip is given: the mix hook wants one, and this one is silent. */
const NO_DETAILS: MediaDetails = { ok: false, duration: 0, width: 0, height: 0, fps: 0, videoCodec: '', videoColor: unknownVideoColor(), videoKbps: 0, bytes: 0, modified: 0, audio: [] }
const NO_VOLUMES: number[] = []
/** What "Discord" fits the file under. */

/** What the timeline's wave reads before any file has been read. */

/** The engine's even slices of a clip's sound, as the waveform and the trim lane read them. */
const PEAKS = 800

/** What a drop area says while a clip is over it or on its way: the whole area answers, not only its frame. */
function DropNotice() {
  return (
    <div className="drop-zone bx-fade-in pointer-events-none absolute inset-0 z-10 grid place-items-center border-2 border-dashed border-accent bg-canvas/85 transition-colors">
      <span className="flex items-center gap-2 bg-accent px-3 py-1.5 text-[14px] font-extrabold text-on-accent">
        <Icon name="plus" size={16} />
        {tr('Drop to add')}
      </span>
    </div>
  )
}

/** What `media-done` reports when an export ends (src-tauri/src/media.rs). */
interface ExportResult {
  id: number
  ok: boolean
  output: string
  error: string
  encoder: string
}

/** Keeps what it last drew while `still`: full screen covers these panes, and the playhead would draw them 30 times a second. */
const Still = memo(({ children }: { still: boolean; children: React.ReactNode }) => children, (_, next) => next.still)

export function SequenceEditor({ sequence, hover, dragging, suspended, clipsDir, screenshotsDir, header, libraryRoots, focusClip, sourceProblem, onBrowse, onExportingChange, onDirtyChange, onShared }: {
  /** The clips and music, with their undo history. */
  sequence: Sequence
  /** A file is over the window. */
  hover: boolean
  /** A library row is being dragged: the stage and the timeline answer it. */
  dragging: boolean
  /** The screenshot editor is in front: this one stays mounted (an export in flight reports to it) but is quiet. */
  suspended: boolean
  clipsDir: string
  /** Where a snapshot of the frame is saved. */
  screenshotsDir: string
  /** The titlebar's slot for the clip's name and the editor's main actions. */
  header: HTMLElement | null
  /** The library's folders (clips, screenshots, recordings): a copy goes beside its clip only inside one of them. */
  libraryRoots: string[]
  focusClip: { id: string; serial: number } | null
  sourceProblem: string
  /** The native picker, for files outside the BuffrX library. */
  onBrowse: () => void
  /** True while an export is writing: closing the window now stops it and deletes its partial file. */
  onExportingChange?: (busy: boolean) => void
  /** True while there are edits no save has written: closing would discard them. */
  onDirtyChange: (dirty: boolean) => void
  /** The panel's Share sheet is open on this file: leave the editor for it. */
  onShared?: () => void
}) {
  const { clips, music, commit, select, setMusic } = sequence
  const [playhead, setPlayhead] = useState(0)
  const [playing, setPlaying] = useState(false)
  const wantPlay = useRef(false)
  // A move the person makes (a seek, a cut, a clip change) places the players exactly. Only the playing sequence's own ticks
  // leave a drift to the tolerance, so the flag is set by every other writer of the playhead.
  const placeExact = useRef(false)
  // A placement the playhead already holds renders nothing by itself, so each one also bumps this count: the sync effect runs
  // for it, and the players are placed (a new cut at the same second is not skipped).
  const [placeTick, setPlaceTick] = useState(0)
  const place = useCallback((seconds: number) => {
    placeExact.current = true
    setPlayhead(seconds)
    setPlaceTick((tick) => tick + 1)
  }, [])
  // Two players take turns: the clip on screen in one, the clip after it loaded in the other.
  const players = [useRef<HTMLVideoElement>(null), useRef<HTMLVideoElement>(null)] as const
  const stage = useRef<HTMLDivElement>(null)
  const [failedPaths, setFailedPaths] = useState<ReadonlySet<string>>(() => new Set())
  // A picture WebView2 cannot decode (HEVC without Windows' codec pack, an MKV) plays from one cached H.264
  // copy, made once per file, as the single-clip preview does. The original still feeds the track copies and
  // the export.
  const [proxies, setProxies] = useState<ReadonlyMap<string, string>>(() => new Map())
  const [proxying, setProxying] = useState<ReadonlyMap<string, number>>(() => new Map())
  const proxyAsked = useRef(new Set<string>())
  const proxyJobs = useRef(new Set<number>())
  const [focus, setFocus] = useState<'preview' | 'trim'>('trim')
  const [tab, setTab] = useState<'edit' | 'color' | 'effects' | 'export'>('edit')
  // Compare: the picture as the file holds it, without the grade or the crop.
  const [compare, setCompare] = useState(false)
  // Full screen: the picture and its transport take the whole window, and the window itself the whole screen, both in one frame.
  const [fullscreen, showFullscreen] = useState(false)
  const wantFullscreen = useRef(false)
  const setFullscreen = useCallback((on: boolean) => {
    if (wantFullscreen.current === on) return  // every call resizes the window
    wantFullscreen.current = on
    switchFullscreen(on, () => flushSync(() => showFullscreen(on)))
  }, [])
  useEffect(() => () => setFullscreen(false), [setFullscreen])
  const [scope, setScope] = useState<Scope>('all')
  const [makeFor, setMakeFor] = useState<MakeFor>('original')
  const replacingRef = useRef(false)
  const [replacing, setReplacing] = useState(false)
  const [confirmReplace, setConfirmReplace] = useState(false)
  // The Selection: the id of the clip whose active part the preview is held to. Null is the whole sequence. Only the id lives here;
  // the part is the clip's own `active`, so a split, a delete or an undo keeps it valid without a second index.
  const [selectedClip, setSelectedClip] = useState<string | null>(null)
  const focusedSerial = useRef(0)
  useEffect(() => {
    if (!focusClip || focusedSerial.current === focusClip.serial) return
    const found = clips.findIndex((entry) => pathKey(entry.path) === focusClip.id)
    if (found < 0) return
    focusedSerial.current = focusClip.serial
    setSelectedClip(null)
    setPlaying(false)
    wantPlay.current = false
    place(clipStart(clips, found))
  }, [clips, focusClip])

  const total = sequenceLength(clips)
  // A clip that has left the sequence takes its Selection with it: the id finds nothing, and the preview is the sequence again.
  const selectedIndex = selectedClip === null ? -1 : clips.findIndex((entry) => entry.id === selectedClip)
  const selectedPart = selectedIndex >= 0 ? Math.min(clips[selectedIndex].active, clips[selectedIndex].parts.length - 1) : -1
  const span = useMemo(() => (selectedIndex >= 0 ? partSpan(clips, selectedIndex, selectedPart) : null), [clips, selectedIndex, selectedPart])
  // The playhead stays in sequence seconds everywhere. A Selection holds it inside its part (the end included), so it never reads
  // the sequence lookup for its own end: a boundary there belongs to the next clip.
  const at = span ? holdInSpan(span, playhead) : Math.min(Math.max(0, playhead), total)
  const located = locate(clips, at)
  const index = span ? span.index : Math.max(0, Math.min(clips.length - 1, located.index))
  const empty = clips.length === 0
  const clip = clips[index] ?? EMPTY_CLIP
  const clock = previewClock(span, at, total)
  const sourceTime = span ? spanSource(span, at) : located.sourceTime
  const sourceRef = useRef(sourceTime)
  sourceRef.current = sourceTime
  const activeSlot = playerSlot(index)
  const slotClip = (slot: 0 | 1): SequenceClip | null => {
    const i = slotClipIndex(index, slot, clips.length)
    return i < 0 ? null : clips[i]
  }
  const slotA = slotClip(0)
  const slotB = slotClip(1)
  const detailsOf = (entry: SequenceClip | null): MediaDetails =>
    entry
      ? {
          ok: true,
          duration: entry.duration,
          width: entry.width,
          height: entry.height,
          fps: entry.fps,
          videoCodec: '',
          videoColor: clipVideoColor(entry),
          videoKbps: 0,
          bytes: entry.bytes,
          modified: entry.modified ?? 0,
          audio: entry.audio,
        }
      : NO_DETAILS
  const detailsA = useMemo(() => detailsOf(slotA), [slotA])
  const detailsB = useMemo(() => detailsOf(slotB), [slotB])
  const gainsOf = (entry: SequenceClip | null) =>
    entry ? monitorGains(entry.volumes, entry.muted, entry.solo, entry.audio.length, mixIsDerived(audioLayout(entry.audio)), entry.master, isolatedTracks(entry.audio)) : NO_VOLUMES
  const gainsA = useMemo(() => gainsOf(slotA), [slotA])
  const gainsB = useMemo(() => gainsOf(slotB), [slotB])
  const failed = !empty && failedPaths.has(clip.path)

  // Sound, once per file, for every clip on the timeline, and keyframes for the one on screen. The reads are shared
  // and capped (media_queue.ts), and are asked for one after another: past eight waiting the queue drops its oldest.
  // A source replaced in place keeps its path, so its size and write time are what ask for the new bytes to be read.
  const [probes, setProbes] = useState<ReadonlyMap<string, MediaProbe>>(() => new Map())
  const [failedSound, setFailedSound] = useState<ReadonlySet<string>>(() => new Set())
  const [mediaEpoch, setMediaEpoch] = useState(0)
  const stamps = useRef(new Map<string, string>())
  const files = clips.map((entry) => `${entry.path}|${entry.bytes}|${entry.modified}`).join('\n')
  useEffect(() => {
    let live = true
    for (const entry of clips) {
      const stamp = `${entry.bytes}|${entry.modified}`
      // A file rewritten under the same name would otherwise keep the wave of its old bytes.
      if (stamps.current.has(entry.path) && stamps.current.get(entry.path) !== stamp) mediaWork.forget(entry.path)
      stamps.current.set(entry.path, stamp)
    }
    const paths = [...new Set(clips.map((entry) => entry.path))]
    setProbes(new Map(paths.map((path) => [path, mediaWork.cached(path, PEAKS)])))
    setFailedSound(new Set())
    void (async () => {
      for (const path of paths) {
        const tracks = await mediaWork.peaks(path, PEAKS)
        if (!live) return
        // A failed read is not cached, so it is said rather than left looking like a silent track.
        if (tracks) setProbes((current) => new Map(current).set(path, mediaWork.cached(path, PEAKS)))
        else setFailedSound((current) => new Set(current).add(path))
      }
    })()
    return () => {
      live = false
      for (const path of paths) mediaWork.release(path)
    }
  }, [files, mediaEpoch]) // eslint-disable-line react-hooks/exhaustive-deps -- the key names every file and its bytes
  const [keys, setKeys] = useState<{ path: string; keyframes: number[] }>({ path: '', keyframes: [] })
  useEffect(() => {
    const path = clip.path
    if (!path) return
    let live = true
    void mediaWork.keyframes(path).then((keyframes) => {
      if (live && keyframes) setKeys({ path, keyframes })
    })
    return () => { live = false }
  }, [clip.path, clip.bytes, clip.modified, mediaEpoch])

  const update = useCallback((patch: Partial<SequenceClip>, key?: string) => {
    commit((list) => list.map((entry, i) => (i === index ? { ...entry, ...patch } : entry)), { key })
  }, [index, commit])

  const sameAudioPatch = (clip: SequenceClip, patch: AudioPatch) => (
    (patch.master === undefined || patch.master === clip.master) &&
    (patch.volumes === undefined || JSON.stringify(patch.volumes) === JSON.stringify(clip.volumes)) &&
    (patch.muted === undefined || JSON.stringify(patch.muted) === JSON.stringify(clip.muted)) &&
    (patch.solo === undefined || JSON.stringify(patch.solo) === JSON.stringify(clip.solo))
  )
  const editAudio = useCallback((patch: AudioPatch, coalesce?: string) => {
    if (replacingRef.current) return
    commit((list) => {
      const current = list[index]
      if (!current || sameAudioPatch(current, patch)) return list
      return list.map((entry, i) => (i === index ? { ...current, ...patch } : entry))
    }, { key: coalesce })
  }, [index, commit]) // eslint-disable-line react-hooks/exhaustive-deps -- sameAudioPatch is a pure helper of the patch

  // A lane and its fader are one control: picking a lane puts the keyboard on that track's level.
  const focusMixer = useCallback((trackIndex: number) => {
    setSelectedTrack(trackIndex)
    window.requestAnimationFrame(() => {
      document.querySelector<HTMLInputElement>(`[data-audio-track="${trackIndex}"] input`)?.focus()
    })
  }, [])

  // Colour and effects go to every clip or to this one, as chosen. The crop is one for the whole sequence: a change on
  // the active clip is made on every clip, a clip whose value already matches is left as it is (no new object, nothing to redraw), and a frame placed
  // on this clip lands at the same share of each other clip's picture.
  const look = useCallback((patch: LookPatch) => {
    commit((list) => {
      const source = list[index]
      if (!source) return list
      const changes = Object.entries(patch.look ?? {}) as [keyof SequenceClip['look'], number][]
      const next = list.map((entry, at) => {
        let next = entry
        if ((scope === 'all' || at === index) && changes.some(([key, value]) => entry.look[key] !== value)) next = { ...next, look: { ...entry.look, ...patch.look } }
        if (patch.aspect !== undefined) next = { ...next, aspect: patch.aspect, crop: patch.aspect === 'free' && entry.crop.width > 0 ? entry.crop : centredCrop(entry.width, entry.height, patch.ratio ?? null) }
        else if (patch.crop) {
          const crop = scaleCrop(patch.crop, source, entry)
          if (!sameCrop(entry.crop, crop)) next = { ...next, crop }
        }
        return next
      })
      return next.every((entry, i) => entry === list[i]) ? list : next
    }, { key: `look:${Object.keys(patch.look ?? patch).join()}` })
  }, [index, commit, scope])

  const setParts = useCallback((next: Part[], extra?: Partial<SequenceClip>) => {
    placeExact.current = true
    update({ parts: next, ...extra })
  }, [update])

  const stepHistory = (step: () => void) => {
    placeExact.current = true
    setSelectedClip(null)
    step()
    setPlaceTick((tick) => tick + 1)
  }
  const undo = () => stepHistory(sequence.undo)
  const redo = () => stepHistory(sequence.redo)

  const current = Math.min(clip.active, clip.parts.length - 1)
  const cropOn = clip.aspect !== 'off'
  const cropRatio = ASPECTS.find((entry) => entry.value === clip.aspect)?.ratio ?? null
  const untouched = clip.parts.length === 1 && clip.parts[0][0] <= 0.001 && clip.parts[0][1] >= clip.duration - 0.001
  // The frame is set on the Edit tab, over the whole picture. Elsewhere the preview shows what is kept.
  const cropping = cropOn && tab === 'edit' && !compare && !fullscreen
  const framed = cropOn && !cropping && !compare
  const fitted = useFitted(stage, clip.width, clip.height, framed ? clip.crop : undefined)
  // The toolbar and timeline hold the zoom themselves; the wheel and the keys reach it through this.
  const zoom = useRef<ZoomHandle>(null)
  // Each player carries its own clip's tracks: only the one on screen is connected to the mix, and a
  // screenshot in front of the editor leaves no copy running behind it.
  const mixA = useTrackMix(players[0], slotA?.path ?? '', detailsA, gainsA, !slotA || activeSlot !== 0 || suspended || failedPaths.has(slotA.path), !!slotA && playsAsRecorded(slotA))
  const mixB = useTrackMix(players[1], slotB?.path ?? '', detailsB, gainsB, !slotB || activeSlot !== 1 || suspended || failedPaths.has(slotB.path), !!slotB && playsAsRecorded(slotB))
  const mix = activeSlot === 0 ? mixA : mixB
  // What the picture's sound is: the file's own layout decides, never the capture settings of today.
  const layout = useMemo(() => audioLayout(clip.audio), [clip.audio])
  const asRecorded = playsAsRecorded(clip)
  const monitor = monitorMode(layout, clip.audio.length, asRecorded)
  // A player that is off (a picture that failed, a paused editor) makes no copies, so its 'loading' is not a wait.
  const preparing = clip.audio.length > 1 && monitor !== 'mix' && mix.state === 'loading' && !failed && !suspended
  // The track selected in the Audio section and the timeline: both views share one selection, the
  // first editable track is chosen when the clip changes, and a stale index falls back.
  const editableTracks = useMemo(
    () => audioRows(clip.audio, layout).filter((row) => row.kind === 'source' || row.kind === 'isolated').map((row) => row.index),
    [clip.audio, layout],
  )
  const editableKey = editableTracks.join(',')
  const [selectedTrack, setSelectedTrack] = useState<number | null>(null)
  const selectAudioTrack = useCallback((index: number) => setSelectedTrack(index), [])
  useEffect(() => {
    setSelectedTrack(editableTracks[0] ?? null)
  }, [clip.id]) // eslint-disable-line react-hooks/exhaustive-deps -- clip changes choose the first editable track from that clip
  useEffect(() => {
    setSelectedTrack((current) => (current !== null && editableTracks.includes(current) ? current : editableTracks[0] ?? null))
  }, [editableKey]) // eslint-disable-line react-hooks/exhaustive-deps -- the key names the editable tracks

  // ---------------------------------------------------------------- playback

  const playFrom = (seconds: number) => {
    place(Math.min(Math.max(0, seconds), total))
  }
  // The sequence's own places leave any Selection: a lane, the library, a move or a removal means the whole sequence again.
  const sequenceFrom = (seconds: number) => {
    setSelectedClip(null)
    playFrom(seconds)
  }
  const pausePreview = () => {
    wantPlay.current = false
    setPlaying(false)
    for (const player of players) player.current?.pause()
  }

  // The parts the player on screen is held to: the selected part alone in a Selection, the clip's kept parts otherwise.
  const playParts = (entry: SequenceClip, slot: 0 | 1): Part[] => (span && slot === activeSlot ? [[span.from, span.to]] : entry.parts)

  const showPlayhead = useRef<(now: boolean) => void>(() => undefined)
  const followed = useRef<number | null>(null)  // the second of the player on screen that the playhead last showed
  const togglePlay = useCallback(() => {
    if (wantPlay.current) {
      showPlayhead.current(true)  // the frame on screen: the pause must not step back to the last one the page drew
      wantPlay.current = false
      for (const player of players) player.current?.pause()
      setPlaying(false)
      return
    }
    if (failed) return
    // From the end, the preview starts again: the sequence on its first kept frame, a Selection on the start of its part.
    // The ended player is not played here: it would restart at the removed head of its file. The sync effect places the
    // players first, then starts the one on screen.
    if (span ? restartAt(span, at) !== at : at >= total - 0.05) {
      place(span ? span.start : 0)
      wantPlay.current = true
      setPlaying(true)
      return
    }
    const element = players[playerSlot(index)].current
    if (!element) return
    wantPlay.current = true
    void element.play().catch(() => undefined)
    setPlaying(true)
  }, [at, total, index, place, span, failed])

  const previewFailed = (path: string) => {
    setFailedPaths((previous) => previous.has(path) ? previous : new Set([...previous, path]))
    startProxy(path)
  }

  // Asks once per file for the preview copy; a copy that fails too leaves the file marked unavailable.
  const startProxy = (path: string) => {
    const entry = clips.find((one) => one.path === path)
    if (transport !== 'tauri' || !entry || proxyAsked.current.has(path)) return
    proxyAsked.current.add(path)
    let expected: number | null = null
    let output = ''
    const early = new Map<number, { ok?: boolean }>()
    const offs: (() => void)[] = []
    const finish = (ok: boolean) => {
      for (const off of offs) off()
      if (expected !== null) proxyJobs.current.delete(expected)
      setProxying((current) => {
        const next = new Map(current)
        next.delete(path)
        return next
      })
      if (!ok || !output) return
      setProxies((previous) => new Map(previous).set(path, output))
      setFailedPaths((previous) => {
        const recovered = new Set(previous)
        recovered.delete(path)
        return recovered
      })
    }
    // The listeners go on before the command: a short clip can finish before the reply names its job.
    offs.push(onShell('media-progress', (raw) => {
      const update = raw as { id?: number; value?: number }
      if (expected !== null && update?.id === expected) setProxying((current) => new Map(current).set(path, update.value ?? 0))
    }))
    offs.push(onShell('media-done', (raw) => {
      const done = raw as { id?: number; ok?: boolean }
      if (done?.id === undefined) return
      if (done.id === expected) finish(!!done.ok)
      else early.set(done.id, done)
    }))
    setProxying((current) => new Map(current).set(path, 0))
    void shell<{ output: string; id?: number; cached?: boolean }>('preview_proxy', { input: path })
      .then((result) => {
        output = result.output
        if (result.cached) return finish(true)
        if (result.id === undefined) return finish(false)
        expected = result.id
        proxyJobs.current.add(result.id)
        const done = early.get(result.id)
        if (done) finish(!!done.ok)
      })
      .catch(() => finish(false))
  }
  // A copy still being made ends with the editor.
  useEffect(() => () => {
    for (const id of proxyJobs.current) void shell('media_cancel', { id }).catch(() => undefined)
  }, [])

  // A loaded player takes its place: the active one the playhead, the waiting one its clip's first
  // kept frame, so the boundary swaps two ready pictures instead of loading one.
  const prepare = (slot: 0 | 1) => {
    const element = players[slot].current
    const entry = slotClip(slot)
    if (!entry || !element) return
    // A loaded audio track alone cannot serve as the editor's picture.
    if (!element.videoWidth || !element.videoHeight) {
      element.pause()
      previewFailed(entry.path)
      return
    }
    setFailedPaths((previous) => {
      if (!previous.has(entry.path)) return previous
      const recovered = new Set(previous)
      recovered.delete(entry.path)
      return recovered
    })
    element.playbackRate = entry.speed
    if (slot === activeSlot) element.currentTime = displaySource(playParts(entry, slot), Math.max(0, Math.min(entry.duration, sourceRef.current)))
    else element.currentTime = preloadTime(entry)
    if (slot === activeSlot && wantPlay.current) void element.play().catch(() => undefined)
  }

  // While a cut handle is dragged the players do not chase it: every frame of the drag moved the source time under the playhead, and
  // each move past a quarter second seeked the video, which is what made the trim bar lag. One seek follows the release.
  const trimming = useRef(false)
  const [releaseTick, setReleaseTick] = useState(0)
  const onTrimDrag = useCallback((on: boolean) => {
    trimming.current = on
    if (on) pausePreview()
    if (!on) {
      peeked.current = null
      setReleaseTick((tick) => tick + 1)
    }
  }, [])
  // The Selection's own reconcile, in one place. A change to the held part (another part or clip, its source range, its place on the
  // clock) stops the preview, and a playhead outside the part goes to its start. Declared before the sync effect, so the pause is in
  // place before any player is asked to play. The playhead is read through its ref: a tick never restarts this check.
  const selectionKey = span ? `${clip.id}|${span.part}|${span.from}|${span.to}` : ''
  const headRef = useRef(playhead)
  headRef.current = playhead
  useEffect(() => {
    pausePreview()
    if (!span) return
    if (!inSpan(span, headRef.current)) place(span.start)
    // It re-runs when the held part, its source range or its place on the clock changes; the playhead is read through its ref.
  }, [selectionKey, span?.start, span?.end]) // eslint-disable-line react-hooks/exhaustive-deps -- see the comment above

  // Removing the last clip, or undoing its adding, stops the preview: the next clip added does not start by itself.
  const nothing = clips.length === 0
  useEffect(() => {
    if (nothing) pausePreview()
  }, [nothing]) // eslint-disable-line react-hooks/exhaustive-deps -- pausePreview reads only refs

  // Both players follow the playhead: the active one plays from the sequence's second, the other
  // waits on its clip's first frame until the boundary makes it active.
  useEffect(() => {
    if (failed) {
      pausePreview()
      return
    }
    if (trimming.current) return
    // Paused, or placed by a move or a committed edit, the players go to the exact kept frame: a speed change while paused moves
    // the sequence's source second with no placement, and the picture has to follow it. A playing one is only corrected once it
    // drifts (needsSeek). The flag is spent here, so the next tick is a drift again. A placement made before a player has its
    // metadata is not lost: prepare places that player when the metadata arrives.
    const exact = placeExact.current || !wantPlay.current
    placeExact.current = false
    players.forEach((ref, slot) => {
      const element = ref.current
      const entry = slotClip(slot as 0 | 1)
      if (!element || !entry) return
      element.playbackRate = entry.speed
      if (element.readyState < 1) return
      const target = slot === activeSlot ? displaySource(playParts(entry, slot as 0 | 1), Math.min(entry.duration, sourceTime)) : preloadTime(entry)
      if (needsSeek(element.currentTime, target, exact, slot === activeSlot ? followed.current : null)) element.currentTime = target
      if (slot === activeSlot) {
        if (wantPlay.current && element.paused) void element.play().catch(() => undefined)
      } else if (!element.paused) element.pause()
    })
  }, [activeSlot, sourceTime, slotA, slotB, releaseTick, placeTick, span?.from, span?.to, failed]) // eslint-disable-line react-hooks/exhaustive-deps -- playParts reads the span, which its bounds name

  // The clip plays only what it keeps, and the end of its last part hands over to the next clip,
  // whose player is already loaded and waiting. A player the browser paused mid-clip is started
  // again: an occluded or throttled window must not leave the sequence stopped in its tracks.
  // 3.4: the loop runs only while the sequence plays and stops itself when it is paused, so a paused editor does no work per frame.
  useEffect(() => {
    if (!playing) return
    let frame = 0
    // Moving the playhead draws the whole editor again. Once per frame of the clip is all there is to see, not once per refresh
    // of a 165 Hz screen; in full screen only the seek bar shows it, and 30 a second is smooth there.
    const rate = fullscreen ? 30 : clip.fps || 60
    let drawn = -1
    showPlayhead.current = (now) => {
      const element = players[activeSlot].current
      if (!element) return
      const step = Math.floor(element.currentTime * rate)
      if (!now && step === drawn) return
      drawn = step
      followed.current = element.currentTime
      setPlayhead(span ? spanAt(span, element.currentTime) : clipStart(clips, index) + outputOffsetOfSource(clip, element.currentTime))
    }
    const still = stillWatch()
    const tick = () => {
      const element = players[activeSlot].current
      if (element) {
        // A Selection is one bounded part: its end finishes the preview on its own last kept image, and never hands over.
        const parts: Part[] = span ? [[span.from, span.to]] : clip.parts
        const step = playbackStep({
          wantPlay: wantPlay.current,
          paused: element.paused,
          ended: element.ended,
          currentTime: element.currentTime,
          end: parts[parts.length - 1][1],
          last: span ? true : index + 1 >= clips.length,
        })
        if (step === 'restart') void element.play().catch(() => undefined)
        else if (step === 'advance') {
          const jump = playbackJump(parts, element.currentTime)
          if (jump !== null) element.currentTime = jump
          showPlayhead.current(jump !== null)
          // WebKitGTK can stop to buffer and never go on, with the player still saying that it plays.
          if (isLinux() && still(element.currentTime, performance.now())) {
            element.pause()
            void element.play().catch(() => undefined)
          }
        } else if (step === 'handover') place(clipStart(clips, index + 1))
        else if (step === 'finish') {
          wantPlay.current = false
          setPlaying(false)
          element.pause()
          place(span ? span.end : total)
        }
      }
      if (wantPlay.current) frame = requestAnimationFrame(tick)
    }
    frame = requestAnimationFrame(tick)
    return () => {
      cancelAnimationFrame(frame)
      showPlayhead.current = () => undefined
      followed.current = null
    }
  }, [playing, clip, index, clips, total, activeSlot, place, span, fullscreen])

  // A cut part is skipped when playback starts, as on the stage of the single-clip editor.
  // The playhead and the player go to a second of the clip under the given parts. A committed cut passes its own parts:
  // the render's clip still holds the parts that were just replaced, and mapping through them placed the playhead wrongly.
  const placeIn = useCallback((parts: Part[], t: number) => {
    const jump = playbackJump(parts, t)
    const next = jump === null ? t : jump
    place(clipStart(clips, index) + outputOffsetOfSource({ ...clip, parts }, next))
    const element = players[playerSlot(index)].current
    if (element) element.currentTime = displaySource(parts, next)
  }, [clip, clips, index, place])
  // A seek from the cut lane's pointer. In a Selection it selects the part the second lands in, so the lane and the preview agree.
  // It writes `active` only when that part changes: a seek drag reports every move, and the same part is not written again.
  const seekSource = useCallback((t: number) => {
    const jump = playbackJump(clip.parts, t)
    const part = partAt(clip.parts, jump === null ? t : jump)
    if (span && part >= 0 && part !== span.part) select((list) => list.map((entry, i) => (i === index ? { ...entry, active: part } : entry)))
    placeIn(clip.parts, t)
  }, [clip.parts, span, placeIn, select, index])
  // The keys (the arrows, the frame steps, Home and End) never leave a Selection: they are held to its part. In the sequence they seek as before.
  const seekInSpan = (t: number) => {
    if (!span) return seekSource(t)
    const source = Math.min(Math.max(t, span.from), span.to)
    place(spanAt(span, source))
    const element = players[playerSlot(index)].current
    if (element) element.currentTime = displaySource([[span.from, span.to]], source)
  }

  const [splitFlash, setSplitFlash] = useState<{ at: number; id: number } | null>(null)
  const splitHere = useCallback(() => {
    const result = split(clip.parts, sourceTime)
    if (!result) return
    setSplitFlash({ at, id: Date.now() })
    setParts(result.parts, { active: result.active })
  }, [clip.parts, sourceTime, at, setParts])
  const deletePartAt = useCallback((part: number) => {
    const result = remove(clip.parts, part)
    if (!result) return
    setParts(result.parts, { active: result.active })
    placeIn(result.parts, result.parts[result.active][0])
  }, [clip.parts, setParts, placeIn])
  const deletePart = useCallback(() => deletePartAt(current), [deletePartAt, current])
  const canSplit = split(clip.parts, sourceTime) !== null
  const canDelete = clip.parts.length > 1

  // A committed trim selects its clip's part: the Selection follows the edit. The reconcile effect then holds the playhead.
  const applyEdge = useCallback((part: number, edge: 'in' | 'out', t: number) => {
    if (!clip.parts[part]) return
    const next = moveEdge(clip.parts, part, edge, t, clip.duration, SHORTEST)
    peeked.current = null
    if (sameParts(next, clip.parts)) selectPart(part)
    else setParts(next, { active: part })
    setSelectedClip(clip.id)
    placeIn(next, edge === 'in' ? next[part][0] : lastShownSource(next[part]))
  }, [clip.id, clip.parts, clip.duration, setParts, placeIn])
  const applyPart = useCallback((part: number, from: number) => {
    const entry = clip.parts[part]
    if (!entry) return
    const next = movePart(clip.parts, part, from - entry[0], clip.duration)
    peeked.current = null
    if (sameParts(next, clip.parts)) selectPart(part)
    else setParts(next, { active: part })
    setSelectedClip(clip.id)
    placeIn(next, next[part][0])
  }, [clip.id, clip.parts, clip.duration, setParts, placeIn])
  /** Moves a block of the video lane to another place, past other clips too (sequence.ts moveBlock). */
  const moveTo = (from: number, to: number) => {
    const next = moveBlock(clips, from, to)
    if (!next) return
    const block = blocksOf(next.clips).find((entry) => entry.clip === next.clip && entry.part === next.part)!
    pausePreview()
    setSelectedClip(null)
    commit(next.clips)
    place(block.start + 0.001)
  }
  // While a grip is dragged the picture shows the second under it, one seek at a time.
  const peeked = useRef<number | null>(null)
  const showPeeked = () => {
    const element = players[playerSlot(index)].current
    if (!element || element.seeking || peeked.current === null) return
    element.currentTime = displaySource([[0, clip.duration]], peeked.current)
    peeked.current = null
  }
  const peek = (t: number) => {
    peeked.current = t
    showPeeked()
  }
  const selectPart = (part: number) => {
    if (clip.active !== part) select((list) => list.map((entry, i) => (i === index ? { ...entry, active: part } : entry)))
  }
  const blockOf = (clipIndex: number, part: number) => clips.slice(0, clipIndex).reduce((sum, entry) => sum + entry.parts.length, 0) + part

  // ---------------------------------------------------------------- export

  const [defaults] = useState(loadExportDefaults)
  const [quality, setQuality] = useState(defaults.quality)
  const [resolution, setResolution] = useState(defaults.resolution)
  const [hdrChoice, setHdrChoice] = useState<HdrExportChoice>('keep')
  const hdrPlan = hdrExportPlan(clips.map((entry, i) => ({
    classification: clipVideoColor(entry).classification,
    graded: !isPlain(entry.look) || (i > 0 && entry.transition !== 'cut'),
  })))
  // The saved copy's name. It follows the generated default (the clip's name and "edit"/"sequence") until a
  // person types one; from then on their name stays, across cuts, a second save and to the Share sheet.
  // "<clip> (edit)": the library reads that name back as an edit of the clip it sits beside.
  const generatedName = `${stem(clips[0]?.path ?? '') || 'buffrx'} (${new Set(clips.map((entry) => entry.path)).size > 1 ? 'sequence' : 'edit'}).mp4`
  const [typedName, setTypedName] = useState<string | null>(null)
  const exportName = typedName ?? generatedName
  const nameCheck = exportFileName(exportName)
  const [exportBusy, setExportBusy] = useState(false)
  const [exporting, setExporting] = useState<{ id: number; value: number }[]>([])
  const exportingRef = useRef(exporting)
  exportingRef.current = exporting
  const [done, setDone] = useState<string | null>(null)
  const [doneSignature, setDoneSignature] = useState('')
  const [doneShareable, setDoneShareable] = useState(false)
  const settles = useRef(new Map<number, (result: ExportResult) => void>())
  const endedEarly = useRef(new Map<number, ExportResult>())
  const shareAfter = useRef(false)
  const saveSignature = useRef('')
  const shareSignature = useRef('')
  const shareIsCopy = useRef(false)

  const exportSignature = JSON.stringify([
    clips.map((c) => [c.path, c.parts, c.crop, c.speed, c.volumes, c.muted, c.master, c.look, c.transition]),
    quality, resolution, makeFor, music, jobDynamicRange(hdrPlan, hdrChoice),
  ])
  const signatureRef = useRef(exportSignature)
  signatureRef.current = exportSignature
  const dirty = clips.length > 0 && sequence.edited && (!done || doneSignature !== exportSignature)
  useEffect(() => onDirtyChange(dirty), [dirty, onDirtyChange])

  useEffect(() => {
    const offProgress = onShell('media-progress', (data) => {
      const { id, value } = data as { id: number; value: number }
      if (proxyJobs.current.has(id)) return
      setExporting((list) => list.map((entry) => (entry.id === id ? { id, value } : entry)))
    })
    const offDone = onShell('media-done', (data) => {
      const result = data as ExportResult
      if (proxyJobs.current.has(result.id)) return
      const settle = settles.current.get(result.id)
      if (!settle && !exportingRef.current.some((entry) => entry.id === result.id)) {
        endedEarly.current.set(result.id, result)
        return
      }
      setExportBusy(false)
      setExporting((list) => list.filter((entry) => entry.id !== result.id))
      if (!settle) return
      settles.current.delete(result.id)
      settle(result)
    })
    return () => {
      offProgress()
      offDone()
    }
  }, [])

  // The panel draws the sheet; the editor leaves only after the engine accepted the file, so a refused share
  // does not take the person away from the edit. Save & share and the saved card's Share both end here.
  const shareFile = useCallback((file: string) => {
    void attempt(tr('The share sheet did not open'),
                 () => shareThenLeave(() => engine.share(file), () => onShared?.()))
  }, [onShared])

  const settle = useCallback((result: ExportResult) => {
    onExportingChange?.(false)
    const wasReplacing = replacingRef.current
    replacingRef.current = false
    setReplacing(false)
    if (result.ok) {
      setDone(result.output)
      setDoneSignature(saveSignature.current)
      setDoneShareable(shareIsCopy.current)
      saveToast(tr('Saved'), `${fileName(result.output)}${result.encoder === 'copy' ? ` · ${tr('lossless copy')}` : ''}`)
      // A save that goes straight to the Share sheet does not also open Explorer: the sheet is the destination.
      if (!shareAfter.current) void attempt(tr('Not shown'), () => engine.reveal({ file: result.output, kind: 'clip' } as MediaItem))
      void engine.notifyLibrary().catch(() => undefined)
      if (wasReplacing) {
        // The source has changed on disk. Reset its edit only if nothing arrived or changed while saving.
        const signature = saveSignature.current
        void loadDetails(result.output).then((details) => {
          if (!details.ok || signatureRef.current !== signature) {
            toast('info', tr('Original replaced'), tr('Reopen the video before making further edits.'))
            return
          }
          mediaWork.forget(result.output)
          // Same path, new bytes: the reads of the old file are gone, so the wave and cuts are read again.
          setSelectedClip(null)
          setMediaEpoch((epoch) => epoch + 1)
          sequence.reset([newClip({ path: result.output, name: fileName(result.output), duration: details.duration,
            width: details.width, height: details.height, fps: details.fps, bytes: details.bytes, videoKbps: details.videoKbps,
            modified: details.modified, videoColor: details.videoColor, audio: details.audio })])
          place(0)
          setFailedPaths(new Set())
          proxyAsked.current.delete(result.output)
          setProxying((current) => {
            const next = new Map(current)
            next.delete(result.output)
            return next
          })
          setProxies((current) => {
            const next = new Map(current)
            next.delete(result.output)
            return next
          })
          // The source was rewritten: its signature is no longer the one the save was measured
          // against, so the old card would immediately claim the edit changed. Start clean.
          setDone(null)
          players.forEach((ref) => ref.current?.load())
        }).catch(() => toast('info', tr('Original replaced'), tr('Reopen the video before making further edits.')))
      }
      if (shareAfter.current && canShareSaved(shareSignature.current, signatureRef.current, shareIsCopy.current))
        shareFile(result.output)
      else if (shareAfter.current) toast('info', tr('Clip saved'), tr('Your edit changed while saving. Save it again to share the latest version.'))
    } else if (result.error !== 'cancelled') {
      toast('error', tr('The export failed'), result.error)
    }
    shareAfter.current = false
  }, [sequence.reset, onExportingChange, shareFile])

  const base = clips[0] ?? EMPTY_CLIP
  // The picture that sets the output shape is the first clip's frame as it is kept: a portrait crop
  // exported at 720p is 720 tall and narrow, not a 16:9 stretch of it.
  const frame = base.crop.width > 0 && (base.crop.width < base.width || base.crop.height < base.height) ? base.crop : base
  const outSize = exportSize(clips, frame, resolution)
  const shape = exportShape(makeFor, clips, outSize, frame)
  const estimate = total > 0 && !(shape.video_kbps !== undefined && shape.video_kbps < 200)
    ? estimateBytes(clips, shape, makeFor === 'discord' ? 0 : quality, jobDynamicRange(hdrPlan, hdrChoice) === 'sdr')
    : 0
  const soundProblem = joinSoundProblem(clips)
  const soundWarning = soundProblem === 'tracks' ? TRACK_MISMATCH
    : soundProblem === 'kinds' ? SOUND_KIND_MISMATCH
      : soundProblem === 'isolated' ? SOUND_ISOLATED_MISMATCH : null
  // An imported AVI or WebM cannot hold what the export writes: it is saved as a copy.
  const canReplace = clips.length === 1 && !clips[0].timelineSession && !/\.(avi|webm)$/i.test(clips[0].path)
  // A source problem belongs to the Timeline clip it names, so it only blocks an export the sequence would
  // actually read it for: an ordinary sequence of library clips exports while a session is still preparing.
  const exportable = total >= 0.5 && !!clipsDir && clips.length > 0 && !soundProblem && (!sourceProblem || !clips.some((entry) => entry.timelineSession))

  const runExport = async (share: boolean, replace = false) => {
    if (exportBusy || !exportable || (replace && !canReplace)) return
    const chosen = exportFileName(exportName)
    if (!replace && chosen.error) {
      toast('error', tr('The copy needs a name'), chosen.error)
      return
    }
    setTab('export')
    setExportBusy(true)
    onExportingChange?.(true)
    shareAfter.current = share
    saveSignature.current = exportSignature
    shareSignature.current = exportSignature
    shareIsCopy.current = !replace
    if (replace) {
      replacingRef.current = true
      setReplacing(true)
      wantPlay.current = false
      setPlaying(false)
      players.forEach((ref) => ref.current?.pause())
    }
    setDone(null)
    const target = replace ? clips[0].path : await attempt(tr('The export did not start'), () => uniquePath(inFolder(copyFolder(clips[0].path, clipsDir, libraryRoots), chosen.name)))
    if (target === undefined) { setExportBusy(false); onExportingChange?.(false); replacingRef.current = false; setReplacing(false); return }
    const { size, ...fit } = exportShape(makeFor, clips, outSize, frame)
    if (fit.video_kbps !== undefined && fit.video_kbps < 200) {
      toast('error', tr('Too long for Discord'), tr('Shorten the edit, or make it for Original and share a link.'))
      setExportBusy(false); onExportingChange?.(false); replacingRef.current = false; setReplacing(false)
      return
    }
    const sized = { out_width: size?.width ?? 0, out_height: size?.height ?? 0, ...fit, ...(music ? { music: music.path, music_volume: music.volume } : {}) }
    const inputs = exportInputs(clips)
    const dynamicRange = jobDynamicRange(hdrPlan, hdrChoice)
    const range = dynamicRange ? { dynamic_range: dynamicRange } : {}
    const job = clips.length === 1
      ? { ...inputs[0], output: target, replace_original: replace, fail_if_exists: !replace, quality: makeFor === 'discord' ? 0 : quality, ...sized, ...range }
      : { output: target, inputs, fail_if_exists: true, quality: makeFor === 'discord' ? 0 : quality, fit_pad: true, ...sized, ...range }
    const id = await attempt(tr('The export did not start'), () => shell<number>('media_export', { job }))
    if (id === undefined) { setExportBusy(false); onExportingChange?.(false); replacingRef.current = false; setReplacing(false); return }
    const ended = endedEarly.current.get(id)
    if (ended) {
      endedEarly.current.delete(id)
      setExportBusy(false)
      settle(ended)
    } else {
      settles.current.set(id, settle)
      setExporting((list) => [...list, { id, value: 0 }])
    }
  }

  const takeOut = (id: string) => {
    const removed = clips.findIndex((entry) => entry.id === id)
    const next = clips.filter((entry) => entry.id !== id)
    setSelectedClip(null)
    commit(next)
    if (next.length) place(clipStart(next, Math.min(removed, next.length - 1)))
    else place(0)
  }

  const trimTimeline = (side: 'from' | 'to') => {
    const next = trimTimelineAt(clips, index, sourceTime, side)
    if (!next || !clip.timelineSession) return
    setSelectedClip(null)
    commit(next)
    wantPlay.current = false
    setPlaying(false)
    const matching = next.map((entry, i) => entry.timelineSession === clip.timelineSession ? i : -1).filter((i) => i >= 0)
    const target = side === 'from' ? matching[0] : matching[matching.length - 1]
    const boundary = clipStart(next, target) + (side === 'to' ? Math.max(0, clipOutputLength(next[target]) - 0.001) : 0)
    place(boundary)
  }

  // Clip navigation returns to the sequence; selecting a cut is the explicit way to preview one part again.
  const goPrevious = () => {
    const offsetInClip = at - clipStart(clips, index)
    sequenceFrom(offsetInClip > 0.5 || index === 0 ? clipStart(clips, index) : clipStart(clips, index - 1))
  }
  const goNext = () => {
    if (index + 1 < clips.length) sequenceFrom(clipStart(clips, index + 1))
  }

  // ---------------------------------------------------------------- keyboard and wheel

  const [help, setHelp] = useState(false)
  // The frame on screen, with its crop and colour, saved beside the other screenshots.
  const snapshot = async () => {
    const element = players[activeSlot].current
    const folder = screenshotsDir || (clipsDir ? inFolder(clipsDir, 'Screenshots') : '')
    if (!element?.videoWidth || !folder) return toast('info', tr('No frame to save'), tr('The picture is not ready yet.'))
    // A preview copy can be smaller than the file: the crop is taken as the same share of what is shown.
    const k = element.videoWidth / (clip.width || element.videoWidth)
    const whole = clip.aspect === 'off' || !clip.crop.width
    const from = whole ? { x: 0, y: 0, width: element.videoWidth, height: element.videoHeight } : { x: clip.crop.x * k, y: clip.crop.y * k, width: clip.crop.width * k, height: clip.crop.height * k }
    const canvas = document.createElement('canvas')
    canvas.width = Math.round(from.width)
    canvas.height = Math.round(from.height)
    const context = canvas.getContext('2d')!
    // With a look on, the dressed picture is the one saved: the look's own canvas, drawn at the video's size for it.
    const dressed = compare ? null : shellRef.current?.querySelector<HTMLCanvasElement>(`[data-slot="${activeSlot}"] canvas[data-look]`)
    dressed?.dispatchEvent(new Event('still'))
    const k2 = dressed ? dressed.width / element.videoWidth : 1
    context.drawImage(dressed ?? element, from.x * k2, from.y * k2, from.width * k2, from.height * k2, 0, 0, canvas.width, canvas.height)
    dressed?.dispatchEvent(new Event('live'))
    await attempt(tr('The frame was not saved'), async () => {
      const bytes = await blobBase64(canvas, 'image/png')
      const stamp = new Date().toLocaleString('sv').replace(/:/g, '-')
      const path = await shell<string>('write_image', { path: inFolder(folder, `Screenshot ${stamp}.png`), bytesBase64: bytes, replace: false })
      saveToast(tr('Screenshot saved'), fileName(path))
      void engine.notifyLibrary().catch(() => undefined)
    })
  }
  const suspendedRef = useRef(suspended)
  suspendedRef.current = suspended
  // Behind the screenshot editor nothing keeps playing.
  useEffect(() => {
    if (!suspended) return
    setFullscreen(false)
    wantPlay.current = false
    setPlaying(false)
    for (const player of players) player.current?.pause()
  }, [suspended]) // eslint-disable-line react-hooks/exhaustive-deps -- the players are refs
  // A right click: on a clip's block in the sequence lane, or on a part of the active clip's trim bar.
  const [menu, setMenu] = useState<{ index: number; part: number; x: number; y: number } | null>(null)
  const menuItems = (() => {
    if (!menu) return []
    const target = clips[menu.index]
    if (!target) return []
    const whole = target.parts.length === 1 && target.parts[0][0] <= 0.001 && target.parts[0][1] >= target.duration - 0.001
    const rewrite = (change: (entry: SequenceClip) => SequenceClip) => commit((list) => list.map((entry, i) => (i === menu.index ? change(entry) : entry)))
    const block = blockOf(menu.index, menu.part)
    const blocks = blockOf(clips.length, 0)
    return [
      ...(target.parts.length > 1 ? [{ id: 'part', label: tr('Delete this part'), onAction: () => {
        if (menu.index === index) return deletePartAt(menu.part)
        rewrite((entry) => {
          const result = remove(entry.parts, menu.part)
          return result ? { ...entry, parts: result.parts, active: result.active } : entry
        })
      } }] : []),
      { id: 'earlier', label: tr('Move earlier'), isDisabled: block === 0, onAction: () => moveTo(block, block - 1) },
      { id: 'later', label: tr('Move later'), isDisabled: block === blocks - 1, onAction: () => moveTo(block, block + 1) },
      {
        id: 'reset',
        label: tr('Reset the trim'),
        isDisabled: whole,
        onAction: () => {
          rewrite((entry) => ({ ...entry, parts: [[0, entry.duration]], active: 0 }))
          if (menu.index === index) placeIn([[0, clip.duration]], sourceTime)
        },
      },
      {
        id: 'fresh',
        label: tr('Start this clip over'),
        onAction: () => rewrite(startOver),
      },
      { id: 'remove', label: tr('Remove clip'), onAction: () => takeOut(target.id) },
    ]
  })()
  const frameStep = 1 / (clip.fps || 60)
  const cycleTransition = (i: number) => {
    const order: Transition[] = ['cut', 'fade', 'flash']
    commit((list) => list.map((entry, k) => (k === i ? { ...entry, transition: order[(order.indexOf(entry.transition) + 1) % order.length] } : entry)))
  }
  const pickMusic = async () => {
    const path = await attempt(tr('The music was not added'), () => shell<string | null>('pick_music'))
    if (path) setMusic({ path, volume: 0.6 })
  }
  // The song runs on the sequence's clock beside the players.
  const song = useRef<HTMLAudioElement>(null)
  useEffect(() => {
    const element = song.current
    if (!element || !music) return
    element.volume = Math.min(1, music.volume)
    if (!playing || suspended) {
      element.pause()
      if (Math.abs(element.currentTime - at) > 0.05) element.currentTime = at
      return
    }
    if (Math.abs(element.currentTime - at) > 0.3) element.currentTime = at
    if (element.paused && !element.ended) void element.play().catch(() => undefined)
  }, [at, playing, suspended, music])

  // What the preview lays over the picture at this moment: the kept frame's share and a transition's dip.
  const shareOf = (entry: SequenceClip): [number, number, number, number] =>
    entry.crop.width > 0 && entry.width && entry.height
      ? [entry.crop.x / entry.width, entry.crop.y / entry.height, entry.crop.width / entry.width, entry.crop.height / entry.height]
      : [0, 0, 1, 1]
  const share = shareOf(clip)
  const offset = empty ? 0 : at - clipStart(clips, index)
  let shade = 0
  let shadeWhite = false
  if (!compare && !empty) {
    const fades = fadesOf(index > 0 ? clip.transition : 'cut', clips[index + 1]?.transition ?? 'cut')
    const left = clipOutputLength(clip) - offset
    if (fades.in > 0 && offset < fades.in) [shade, shadeWhite] = [1 - offset / fades.in, fades.inWhite]
    // Not at the very end, where a paused preview rests on the last picture.
    else if (fades.out > 0 && left < fades.out && at < total - 0.01) [shade, shadeWhite] = [1 - left / fades.out, fades.outWhite]
  }
  const perform = (action: EditorAction) => {
    if (action === 'help') return setHelp(true)
    if (action === 'browse') return onBrowse()
    if (action === 'exitFullscreen' && !wantFullscreen.current) return
    if (empty) return
    switch (action) {
      case 'play': return togglePlay()
      case 'fullscreen': return setFullscreen(!wantFullscreen.current)
      case 'compare': return setCompare((on) => !on)
      case 'snapshot': return void snapshot()
      case 'exitFullscreen': return setFullscreen(false)
      case 'split': return splitHere()
      // The selected part goes; when it is the only one the clip does, as in any editor.
      case 'delete': return canDelete ? deletePart() : takeOut(clip.id)
      case 'removeClip': return takeOut(clip.id)
      case 'undo': return undo()
      case 'redo': return redo()
      case 'earlier': return moveTo(blockOf(index, current), blockOf(index, current) - 1)
      case 'later': return moveTo(blockOf(index, current), blockOf(index, current) + 1)
      case 'back1': return seekInSpan(sourceTime - 1)
      case 'forward1': return seekInSpan(sourceTime + 1)
      case 'back5': return seekInSpan(sourceTime - 5)
      case 'forward5': return seekInSpan(sourceTime + 5)
      case 'frameBack': return seekInSpan(sourceTime - frameStep)
      case 'frameForward': return seekInSpan(sourceTime + frameStep)
      // Home and End are the selected part's own start and end in a Selection, the clip's in the sequence.
      case 'clipStart': return seekInSpan(span ? span.from : clip.parts[0][0])
      // The last frame, not the end itself: the end is where the next clip starts.
      case 'clipEnd': return seekInSpan(span ? span.to : lastShownSource(clip.parts[clip.parts.length - 1]))
      case 'previousClip': return goPrevious()
      case 'nextClip': return goNext()
      // Ctrl+Home and Ctrl+End are the whole sequence, whatever the preview holds.
      case 'sequenceStart': return sequenceFrom(0)
      case 'sequenceEnd': return sequenceFrom(total)
      // The part under the playhead, which a scrub does not always make the selected one.
      case 'markIn': return applyEdge(span ? span.part : partUnder(clip.parts, sourceTime), 'in', sourceTime)
      case 'markOut': return applyEdge(span ? span.part : partUnder(clip.parts, sourceTime), 'out', sourceTime)
      case 'zoomIn': return zoom.current?.step(1)
      case 'zoomOut': return zoom.current?.step(-1)
      case 'zoomFit': return zoom.current?.fit()
      case 'resetTrim':
        if (untouched) return
        setSelectedClip(clip.id)
        setParts([[0, clip.duration]], { active: 0 })
        return placeIn([[0, clip.duration]], sourceTime)
      case 'saveCopy': return void runExport(false)
      case 'saveShare': return void runExport(true)
    }
  }
  const performRef = useRef(perform)
  performRef.current = perform
  useEffect(() => {
    const onKey = (event: KeyboardEvent) => {
      if (replacingRef.current || suspendedRef.current) return
      const target = event.target instanceof Element ? event.target : null
      // Tabs, menus and lists move on their own arrows; the rest of the window keeps the keys.
      if (target?.closest('input:not([type="range"]), textarea, select, a, [role="dialog"], [role="menu"], [role="menuitem"], [role="listbox"], [role="option"]')) return
      // A slider or a tab keeps only the keys that move it: S, Space, Delete and Undo still work after using one.
      if (/^(Arrow|Home|End|Page)/.test(event.key) && target?.closest('input[type="range"], [role="slider"], [role="tab"]')) return
      // A clicked button keeps focus; only the keys that press it stay its own, so S, I, O, the
      // arrows and Delete still edit after a click on Split or a Crop shape.
      if (target?.closest('button') && (event.key === ' ' || event.key === 'Enter')) return
      const action = editorAction(event)
      if (!action) return
      // Holding a key repeats only navigation and zoom, never an edit, a toggle or a save.
      const repeats = action === 'back1' || action === 'back5' || action === 'forward1' || action === 'forward5' ||
        action === 'frameBack' || action === 'frameForward' || action === 'zoomIn' || action === 'zoomOut'
      if (event.repeat && !repeats) return
      event.preventDefault()
      performRef.current(action)
    }
    window.addEventListener('keydown', onKey)
    return () => window.removeEventListener('keydown', onKey)
  }, [])

  // The wheel over the picture or the timeline moves the playhead: a notch is a fixed stretch of the timeline
  // as drawn, so a close zoom scrubs finely. Shift is a frame a notch, Ctrl zooms, Alt leaves the wheel to the
  // timeline's own scrolling. A native listener, because React's is passive and cannot stop the page scrolling.
  const shellRef = useRef<HTMLDivElement>(null)
  const onWheel = (event: WheelEvent) => {
    const target = event.target instanceof Element ? event.target : null
    if (!target || replacingRef.current || suspendedRef.current || empty) return
    if (!target.closest('.area-timeline, .area-stage') || target.closest('[role="dialog"]')) return
    if (event.altKey && target.closest('.area-timeline')) return
    // Shift turns the wheel sideways on some systems: take whichever way it moved.
    const raw = Math.abs(event.deltaY) >= Math.abs(event.deltaX) ? event.deltaY : event.deltaX
    const delta = raw * (event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? 400 : 1)
    if (!delta) return
    event.preventDefault()
    if (event.ctrlKey || event.metaKey) {
      zoom.current?.wheel(delta < 0 ? 0.85 : 1.15, sourceTime)
      return
    }
    const speed = clip.speed > 0 ? clip.speed : 1
    let moved: number
    if (event.shiftKey) moved = (Math.sign(delta) * frameStep) / speed
    else {
      const lane = Math.max(200, (shellRef.current?.querySelector('.area-timeline')?.clientWidth ?? 800) - GUTTER)
      moved = delta * ((zoom.current?.span() ?? clip.duration) / speed / lane) * 0.25
    }
    // Playing, the picture is what drives the playhead every frame, so the wheel moves the picture too: the playhead
    // alone would be overwritten by the next frame. The ref keeps a burst of notches adding up before a render.
    const next = Math.min(Math.max(span ? span.start : 0, playheadRef.current + moved), span ? span.end : total)
    playheadRef.current = next
    place(next)
    const element = players[playerSlot(index)].current
    if (span) {
      if (element) element.currentTime = displaySource([[span.from, span.to]], spanSource(span, next))
      return
    }
    const where = locate(clips, next)
    if (element && where.index === index) element.currentTime = displaySource(clip.parts, where.sourceTime)
  }
  const playheadRef = useRef(at)
  playheadRef.current = at
  const wheelRef = useRef(onWheel)
  wheelRef.current = onWheel
  useEffect(() => {
    const element = shellRef.current
    if (!element) return
    const handler = (event: WheelEvent) => wheelRef.current(event)
    element.addEventListener('wheel', handler, { passive: false })
    return () => element.removeEventListener('wheel', handler)
  }, [])

  const editPanel = (content: React.ReactNode) => (empty ? <NothingToEdit /> : <div inert={replacing}>{content}</div>)

  /** A file from the shell or a row from the library: either way every drop area says it is ready. */
  const droppable = hover || dragging

  // The sequence pane's height: what the fixed lanes fill (44 px a sound lane), so no hole is left above Music. It
  // follows the sequence's most lanes, so the picture does not resize from clip to clip. A short window gets less, so
  // the picture keeps 200 px of height, and the lanes give way there.
  const lanes = Math.max(1, ...clips.map((c) => audibleRows(c.audio, audioLayout(c.audio), playsAsRecorded(c)).length))
  const ceiling = Math.max(344, Math.min(460, 292 + lanes * 48))
  return (
    <div ref={shellRef} onMouseDown={keepKeys} onClickCapture={releaseTab} className="editor-workspace editor-shell h-full min-h-0" style={{ '--floor': `clamp(320px, calc(100vh - 334px), ${ceiling}px)`, '--ceiling': `${ceiling}px` } as React.CSSProperties}>
      {/* the picture, and the transport under it */}
      <div inert={replacing} data-drop className={clsx('pane area-stage flex min-h-0 flex-col', (focus === 'preview' || droppable) && 'is-focused')} style={{ viewTransitionName: 'clip-pane' }} data-full={fullscreen || undefined} onPointerDown={() => setFocus('preview')}>
        <h3 className="pane-title">{tr('preview')}</h3>
        <div ref={stage} className="relative min-h-0 flex-1 overflow-hidden bg-black p-2">
          {empty ? (
            <EmptyStage hover={droppable} onBrowse={onBrowse} />
          ) : (
            // The picture sits inside the stage padding, where its fit was measured. Placed on the stage itself it was one
            // padding too far left, with the spare room all on its right.
            <div className="absolute inset-2">
            <div className="absolute" style={{ left: fitted.left, top: fitted.top, width: fitted.width, height: fitted.height, clipPath: framed ? `inset(${share[1] * 100}% ${(1 - share[0] - share[2]) * 100}% ${(1 - share[1] - share[3]) * 100}% ${share[0] * 100}%)` : undefined }}>
              <div className="absolute inset-0 overflow-hidden">
              {([0, 1] as const).map((slot) => {
                const entry = slotClip(slot)
                if (!entry) return null
                const here = slot === activeSlot
                const dressed = !compare && (entry.look.sharp > 0 || entry.look.vig > 0 || entry.look.blur > 0 || hasColor(entry.look))
                return (
                  <div key={`${slot}:${entry.path}:${proxies.get(entry.path) ?? ''}`} data-slot={slot} className={clsx('absolute inset-0', !here && 'pointer-events-none opacity-0')}>
                    <video
                      ref={players[slot]}
                      src={mediaUrl(proxies.get(entry.path) ?? entry.path)}
                      crossOrigin="anonymous"
                      className="absolute inset-0 h-full w-full bg-black"
                      onLoadedMetadata={() => prepare(slot)}
                      onError={() => previewFailed(entry.path)}
                      onSeeked={showPeeked}
                      onPointerDown={cropping || !here ? undefined : (event) => { if (event.button === 0) togglePlay() }}
                      onClick={cropping || !here ? undefined : (event) => { if (event.detail === 0) togglePlay() }}
                      preload="auto"
                      playsInline
                    />
                    {dressed && <LookCanvas video={players[slot]} fps={entry.fps} look={entry.look} crop={shareOf(entry)} speed={entry.speed} className="pointer-events-none absolute inset-0 h-full w-full object-contain" />}
                  </div>
                )
              })}
              {shade > 0 && <div aria-hidden className="pointer-events-none absolute inset-0" style={{ background: shadeWhite ? '#fff' : '#000', opacity: shade }} />}
              </div>
              {failed && proxying.has(clip.path) && (
                <div className="absolute inset-0 grid place-items-center border border-line bg-surface text-center text-[14px] text-muted">
                  <div className="flex items-center gap-2"><Spinner />{trf('Preparing preview… {percent}%', { percent: Math.round((proxying.get(clip.path) ?? 0) * 100) })}</div>
                </div>
              )}
              {failed && !proxying.has(clip.path) && (
                <div className="absolute inset-0 grid place-items-center border border-line bg-surface text-center text-[14px] text-muted">
                  <div><Icon name="alert" size={22} className="mx-auto mb-2 text-warn" />{tr('Preview unavailable for this file. Trimming and exporting still work.')}</div>
                </div>
              )}
              {cropping && <CropOverlay frame={{ width: clip.width, height: clip.height }} crop={clip.crop} onCrop={(crop) => look({ crop })} ratio={cropRatio} />}
            </div>
            </div>
          )}
          {compare && !empty && <span className="absolute left-3 top-3 bg-ink px-2 text-[12px] font-bold text-canvas">{tr('Original')}</span>}
          {droppable && !empty && <DropNotice />}
        </div>
        {!empty && (
          <Transport
            playing={playing}
            fullscreen={fullscreen}
            compare={compare}
            time={clock.time}
            total={clock.total}
            scope={span ? 'selection' : 'sequence'}
            hasNext={index + 1 < clips.length}
            onToggle={togglePlay}
            onPrev={goPrevious}
            onNext={goNext}
            onCompare={() => setCompare((on) => !on)}
            onSnapshot={() => void snapshot()}
            onFullscreen={() => setFullscreen(!wantFullscreen.current)}
            onSeek={(t) => (span ? playFrom(span.start + t) : sequenceFrom(t))}
          />
        )}
      </div>

      {/* the clips' look, then how the sequence is saved */}
      <Still still={fullscreen}>
      <aside className="pane area-inspector flex flex-col">
        <h3 className="pane-title">{empty ? tr('clip') : trf('clip {index}', { index: String(index + 1).padStart(2, '0') })}</h3>
        <Tabs
          label={tr('Editor tools')}
          value={tab}
          onChange={setTab}
          className="mt-1"
          tabs={[
            { id: 'edit', label: tr('Edit'), icon: 'scissors', content: editPanel(<EditTab clip={clip} look={look} update={update} />) },
            { id: 'color', label: tr('Color'), icon: 'palette', content: editPanel(<ColorTab clip={clip} look={look} scope={scope} onScope={setScope} />) },
            { id: 'effects', label: tr('Effects'), icon: 'wand', content: editPanel(<EffectsTab clip={clip} look={look} scope={scope} onScope={setScope} />) },
            {
              id: 'export',
              label: tr('Export'),
              icon: 'share',
              fill: true,
              content: empty ? <NothingToEdit /> : (
                <ExportTab
                  clips={clips.length}
                  canReplace={canReplace}
                  name={exportName}
                  onName={setTypedName}
                  nameError={nameCheck.error}
                  makeFor={makeFor}
                  onMakeFor={setMakeFor}
                  quality={quality}
                  onQuality={(next) => {
                    setQuality(next)
                    saveExportDefaults({ quality: next, resolution })
                  }}
                  resolution={resolution}
                  onResolution={(next) => {
                    setResolution(next)
                    saveExportDefaults({ quality, resolution: next })
                  }}
                  hdr={hdrPlan}
                  hdrChoice={hdrChoice}
                  onHdrChoice={setHdrChoice}
                  frameWidth={frame.width}
                  frameHeight={frame.height}
                  exportable={exportable}
                  estimate={estimate}
                  busy={exportBusy}
                  clipsDir={clipsDir}
                  warning={sourceProblem || soundWarning}
                  replacing={replacing}
                  progress={exporting}
                  onCancel={(id) => void shell('media_cancel', { id })}
                  onReplace={() => setConfirmReplace(true)}
                  onSave={(share) => void runExport(share)}
                  done={done}
                  doneStale={doneSignature !== exportSignature}
                  doneShareable={doneShareable}
                  shareable={canShareSaved(doneSignature, exportSignature, doneShareable)}
                  onShare={() => done && shareFile(done)}
                  onShow={() => done && void attempt(tr('Not shown'), () => engine.reveal({ file: done, kind: 'clip' } as MediaItem))}
                  onCopy={() => done && void attempt(tr('Not copied'), () => engine.copy([done])).then((result) => result !== undefined && toast('success', tr('Copied')))}
                />
              ),
            },
          ]}
        />
      </aside>
      </Still>

      {/* the timeline: its toolbar, then the sequence on one time axis */}
      <div inert={replacing} data-drop className={clsx('pane area-timeline flex min-h-0 flex-col', focus === 'trim' && 'is-focused')} onPointerDown={() => setFocus('trim')}>
        <span className="pane-title num !left-auto right-[10px]">{trf('{time} total', { time: duration(total) })}</span>
        {empty ? (
          <div className="m-3 grid flex-1 place-items-center text-[13px] text-faint">{tr('Added clips appear here.')}</div>
        ) : (
          <div className="flex min-h-0 flex-1 flex-col gap-1.5 px-3 pb-2 pt-2">
            <Still still={fullscreen}>
            <ZoomedTimeline
              handle={zoom}
              tools={<>
              <button type="button" className="editor-tool" title={tr('Cut at the playhead (S or C)')} disabled={!canSplit} onClick={splitHere}><Icon name="scissors" size={15} />{tr('Split')}</button>
              <button type="button" className="editor-tool" title={tr('Delete the selected part, or the clip when it is the only one (Delete)')} onClick={() => (canDelete ? deletePart() : takeOut(clip.id))}><Icon name="trash" size={15} />{tr('Remove')}</button>
              <button type="button" className="editor-tool" title={tr('Add files from your computer (Ctrl+O)')} onClick={onBrowse}><Icon name="plus" size={15} />{tr('Add clip')}</button>
              {clip.timelineSession && (
                <>
                  <button type="button" className="editor-tool" title={tr('Trim the Timeline footage to start at the playhead')} disabled={!!sourceProblem} onClick={() => trimTimeline('from')}>{tr('Keep from here')}</button>
                  <button type="button" className="editor-tool" title={tr('Trim the Timeline footage to end at the playhead')} disabled={!!sourceProblem} onClick={() => trimTimeline('to')}>{tr('Keep to here')}</button>
                </>
              )}
              <div className="flex-1" />
              {(clips.length > 1 || clip.parts.length > 1) && (
                <span title={tr('Preview the selected part, or everything')}>
                  <Segmented
                    size="sm"
                    label={tr('Preview scope')}
                    className="editor-words"
                    value={span ? 'selection' : 'sequence'}
                    onChange={(next) => {
                      // Choosing the Selection holds the active part; choosing the sequence leaves it. A choice already in force
                      // changes nothing. Otherwise the preview pauses, and the playhead stays where it is, read on the sequence's clock.
                      if ((next === 'selection') === (span !== null)) return
                      setSelectedClip(next === 'selection' && clip.parts.length ? clip.id : null)
                      pausePreview()
                    }}
                    options={[{ value: 'selection', label: tr('Part') }, { value: 'sequence', label: tr('All') }]}
                  />
                </span>
              )}
              </>}
              clips={clips}
              active={index}
              part={current}
              time={at}
              sourceTime={sourceTime}
              probes={probes}
              gainsOf={gainsOf}
              failedSound={failedSound}
              selectedTrack={selectedTrack}
              flash={splitFlash}
              keyframes={keys.path === clip.path ? keys.keyframes : undefined}
              onSeek={sequenceFrom}
              onSeekSource={seekSource}
              onSelectPart={selectPart}
              onPeek={peek}
              onSelect={(i, part, t) => {
                if (clips[i] && clips[i].active !== part) select((list) => list.map((entry, k) => (k === i ? { ...entry, active: part } : entry)))
                sequenceFrom(t)
              }}
              onEdge={applyEdge}
              onSlip={applyPart}
              onMove={moveTo}
              onMenu={(i, part, x, y) => setMenu({ index: i, part, x, y })}
              onDrag={onTrimDrag}
              onSelectTrack={focusMixer}
              onTransition={cycleTransition}
              music={music}
              onMusic={(next) => setMusic(next, next ? 'music' : undefined)}
              onPickMusic={() => void pickMusic()}
            />
            </Still>
            {music && <audio ref={song} src={mediaUrl(music.path)} preload="auto" />}
            {soundWarning && <p className="shrink-0 text-[12px] leading-snug text-warn">{soundWarning}</p>}
          </div>
        )}
        {/* Keyboard bindings footer strip: crisp framed mini keycaps matching BuffrX's Keybinds sheet. */}
        <div className="flex h-[28px] shrink-0 items-center justify-between gap-3 border-t border-line bg-canvas px-3 text-[11px] leading-none">
          <div className="flex min-w-0 items-center gap-3.5 overflow-hidden">
            {editorHints().map((h) => (
              <span key={h.key} className="inline-flex shrink-0 items-center gap-1.5 whitespace-nowrap">
                <kbd className="num inline-flex h-[18px] min-w-[20px] items-center justify-center border border-line-strong bg-surface px-1.5 text-[10px] font-bold leading-none text-accent">{h.key}</kbd>
                <span className="text-muted">{h.verb}</span>
              </span>
            ))}
          </div>
          <button
            type="button"
            onClick={() => setHelp(true)}
            className="inline-flex shrink-0 cursor-pointer items-center gap-1.5 text-[11px] text-muted transition-colors hover:text-ink"
            title={tr('Show all keyboard shortcuts (?)')}
          >
            <kbd className="num inline-flex h-[18px] min-w-[20px] items-center justify-center border border-line-strong bg-surface px-1.5 text-[10px] font-bold leading-none text-accent">?</kbd>
            <span>{tr('KEYBINDS')}</span>
          </button>
        </div>
      </div>

      <div inert={replacing} className="contents">
        <Mixer
          clip={clip}
          title={empty ? '' : trf('clip {index}', { index: String(index + 1).padStart(2, '0') })}
          preparing={preparing}
          audioEdit={editAudio}
          selectedTrack={selectedTrack}
          onSelectTrack={selectAudioTrack}
          at={index}
          count={clips.length}
          onClip={(i) => sequenceFrom(clipStart(clips, i))}
          problem={clip.audio.length > 1 && mix.state === 'failed' ? tr('Some tracks could not be opened for the preview. The saved file still uses every track and your edits.') : ''}
          onRetry={mix.state === 'failed' ? mix.retry : null}
        />
      </div>

      {header && !suspended && createPortal(
        <>
          {!empty && (
            <span className="min-w-0 truncate text-[12px] text-muted" title={clip.path}>
              <b className="text-ink">{stem(clip.path)}</b> <span className="num ml-2">{clip.width}×{clip.height} · {trf('{n} fps', { n: Math.round(clip.fps) })}</span>
            </span>
          )}
          <div className="flex-1" />
          <div className="editor-group">
            <IconButton icon="undo" label={tr('Undo (Ctrl+Z)')} isDisabled={!sequence.canUndo || replacing} onPress={undo} />
            <IconButton icon="undo" label={tr('Redo (Ctrl+Y / Ctrl+Shift+Z)')} className="-scale-x-100" isDisabled={!sequence.canRedo || replacing} onPress={redo} />
            <IconButton icon="keyboard" label={tr('Keyboard shortcuts (?)')} onPress={() => setHelp(true)} />
          </div>
        </>,
        header,
      )}

      <DialogBox isOpen={confirmReplace} onClose={() => setConfirmReplace(false)} title={tr('Replace the original?')}
        actions={<><Button variant="ghost" onPress={() => setConfirmReplace(false)}>{tr('Cancel')}</Button>
          <Button variant="danger" onPress={() => { setConfirmReplace(false); void runExport(false, true) }}>{tr('Replace')}</Button></>}>
        {tr('This replaces the original video with your edit.')}{' '}{trashText(tr('The old file goes to the Trash when possible.'), tr('The old file goes to the Recycle Bin when possible.'))}{' '}{tr('Replace works only inside BuffrX folders.')}
      </DialogBox>
      <ContextMenu at={menu ? { x: menu.x, y: menu.y } : null} label={tr('Clip')} items={menuItems} onClose={() => setMenu(null)} />
      <ShortcutsDialog isOpen={help} onClose={() => setHelp(false)} />
    </div>
  )
}
