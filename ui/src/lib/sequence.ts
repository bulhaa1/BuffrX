// The editor's sequence: an ordered list of clips that stay separate until the export joins them.
// Each clip keeps its own parts, crop, colour, speed, sound levels and mutes; the sequence only decides
// the order and how long each clip is on the timeline after its speed. Pure functions, tested on their own.

import type { Part } from './segments.ts'
import { keptLength } from './segments.ts'
import { audioDefaults, audioIsEdited, audioLayout, backupPlaysAsRecorded, exportGains, mixIsDerived, type AudioTrack } from './audio.ts'
import { unknownVideoColor, type VideoColor } from './convert.ts'
import { base64Url, buildLut, hasColor, isPlain, PLAIN, type Look } from './look.ts'
import { pathKey } from './platform.ts'

export interface Crop {
  x: number
  y: number
  width: number
  height: number
}
/** How one clip takes over from the one before it. Fade dips through black, flash through white. */
export type Transition = 'cut' | 'fade' | 'flash'
export const TRANSITION_SECONDS = 0.25
/** One audio track of a source, as the cut lane names it and the preview mixes it. */
export type ClipTrack = AudioTrack

/** One clip as the sequence holds it: a reference to the file and the edits made to it. */
export interface SequenceClip {
  videoKbps?: number
  /** A temporary Timeline chunk must never be replaced in place. */
  timelineSession?: string
  /** A Timeline range removed whole chunks, even if this chunk itself is unchanged. */
  timelineTrimmed?: boolean
  /** The file's path key; a second piece of the same file (moved elsewhere) adds a number. */
  id: string
  path: string
  name: string
  /** The source's own length in seconds. */
  duration: number
  width: number
  height: number
  fps: number
  /** The file's size, which names its cached preview tracks. */
  bytes: number
  /** Last write time, seconds since 1970: it names the cached preview tracks too, because a replaced
   *  file keeps its path and may keep its size. */
  modified?: number
  /** Converted `--media-info` color metadata; absent on legacy clips, where fallback stays ambiguous. */
  videoColor?: VideoColor
  audio: ClipTrack[]
  /** The parts of the source that are kept, in order. A split and a delete leave gaps. */
  parts: Part[]
  /** The part under the playhead in the cut lane. */
  active: number
  aspect: string
  crop: Crop
  /** Per audio track, 1 is unchanged. The export is given exportGains(clip): the levels with their
   *  mutes, and never a solo. */
  volumes: number[]
  /** Per audio track: silenced by its own switch, in the preview and in the export. */
  muted: boolean[]
  /** Per audio track: while any is on, only the soloed tracks are auditioned in the preview. Solo is
   *  never written to a file and never makes the clip edited on its own. */
  solo: boolean[]
  /** One overall level over every source, 1 is unchanged. It is separate from the per-track balance and
   *  reaches the preview and the export exactly once (audio.ts exportGains/monitorGains). */
  master: number
  look: Look
  /** How the sequence arrives at this clip. */
  transition: Transition
  /** 2 plays twice as fast, so the clip is half as long on the sequence. */
  speed: number
}

/** What the engine needs to export one clip of the sequence. */
export interface ExportInput {
  input: string
  segments: Part[]
  crop_x: number
  crop_y: number
  crop_width: number
  crop_height: number
  speed: number
  volumes: number[]
  /** The rest is sent only when set. `lut` is look.ts's table. */
  lut?: string
  sharpen?: number
  vignette?: number
  blur?: number
  fade_in?: number
  fade_out?: number
  fade_in_white?: boolean
  fade_out_white?: boolean
}

/** What the picker knows about a file before it is a clip of the sequence. */
export interface ClipSource {
  path: string
  name: string
  duration: number
  width: number
  height: number
  fps: number
  bytes: number
  /** The video stream's rate, for the size estimate. */
  videoKbps?: number
  /** Last write time, seconds since 1970: it names the cached preview tracks beside the size. */
  modified?: number
  /** Converted `--media-info` color metadata; absent on legacy sources. */
  videoColor?: VideoColor
  audio: ClipTrack[]
}

export function newClip(source: ClipSource): SequenceClip {
  const sound = audioDefaults(source.audio)
  return {
    id: pathKey(source.path),
    path: source.path,
    name: source.name,
    duration: source.duration,
    width: source.width,
    height: source.height,
    fps: source.fps,
    bytes: source.bytes,
    ...(source.videoKbps ? { videoKbps: source.videoKbps } : {}),
    modified: source.modified ?? 0,
    ...(source.videoColor ? { videoColor: source.videoColor } : {}),
    audio: source.audio,
    parts: [[0, source.duration]],
    active: 0,
    aspect: 'off',
    crop: { x: 0, y: 0, width: source.width, height: source.height },
    volumes: sound.volumes,
    muted: sound.muted,
    solo: sound.solo,
    master: sound.master,
    look: PLAIN,
    transition: 'cut',
    speed: 1,
  }
}

/** The clip as it arrived, in its place: the same id, incoming transition and Timeline session. */
export function startOver(clip: SequenceClip): SequenceClip {
  return { ...newClip(clip), id: clip.id, transition: clip.transition, ...(clip.timelineSession ? { timelineSession: clip.timelineSession } : {}) }
}

/** A clip's converted color metadata, or the explicit unknown/ambiguous fallback for legacy clips. */
export function clipVideoColor(clip: SequenceClip): VideoColor {
  return clip.videoColor ?? unknownVideoColor()
}

const speedOf = (clip: SequenceClip) => (clip.speed > 0 ? clip.speed : 1)

/** How long the clip is on the sequence: what it keeps, divided by its speed. */
export function clipOutputLength(clip: SequenceClip): number {
  return keptLength(clip.parts) / speedOf(clip)
}

/** The whole sequence, in seconds of output time. */
export function sequenceLength(clips: SequenceClip[]): number {
  return clips.reduce((sum, clip) => sum + clipOutputLength(clip), 0)
}

/** Where a clip begins on the sequence. */
export function clipStart(clips: SequenceClip[], index: number): number {
  let start = 0
  for (let i = 0; i < index && i < clips.length; i++) start += clipOutputLength(clips[i])
  return start
}

/** The source second a clip shows at `offset` seconds into it on the sequence. */
export function sourceTimeAt(clip: SequenceClip, offset: number): number {
  const speed = speedOf(clip)
  let cursor = 0
  for (let i = 0; i < clip.parts.length; i++) {
    const [from, to] = clip.parts[i]
    const length = Math.max(0, to - from) / speed
    const last = i === clip.parts.length - 1
    if (offset < cursor + length || last) return Math.min(to, from + Math.max(0, offset - cursor) * speed)
    cursor += length
  }
  return 0
}

/** Where in the clip's output a source second sits. A second inside a cut gap sits at the gap. */
export function outputOffsetOfSource(clip: SequenceClip, sourceTime: number): number {
  const speed = speedOf(clip)
  let cursor = 0
  for (const [from, to] of clip.parts) {
    if (sourceTime < from) return cursor
    if (sourceTime < to) return cursor + (sourceTime - from) / speed
    cursor += Math.max(0, to - from) / speed
  }
  return cursor
}

/** The clip the sequence playhead is in, and where it is inside it. */
export function locate(clips: SequenceClip[], outputTime: number): { index: number; offset: number; sourceTime: number } {
  let start = 0
  for (let i = 0; i < clips.length; i++) {
    const length = clipOutputLength(clips[i])
    const last = i === clips.length - 1
    if (outputTime < start + length || last) {
      const offset = Math.min(Math.max(0, outputTime - start), length)
      return { index: i, offset, sourceTime: sourceTimeAt(clips[i], offset) }
    }
    start += length
  }
  return { index: -1, offset: 0, sourceTime: 0 }
}

/** A clip as the join's input: its parts and its own edit. The levels sent are the ones saved: a mute
 *  is a zero here, a solo is ignored because it only auditions the preview, and the one overall level is
 *  folded into the sources once (audio.ts exportGains). */
export function clipExportInput(clip: SequenceClip, next: Transition = 'cut', first = false): ExportInput {
  const cropped = clip.crop.width > 0 && (clip.crop.width < clip.width || clip.crop.height < clip.height)
  return {
    input: clip.path,
    segments: clip.parts,
    crop_x: cropped ? clip.crop.x : 0,
    crop_y: cropped ? clip.crop.y : 0,
    crop_width: cropped ? clip.crop.width : 0,
    crop_height: cropped ? clip.crop.height : 0,
    speed: clip.speed,
    volumes: exportGains(clip.volumes, clip.muted, clip.audio.length, mixIsDerived(audioLayout(clip.audio)), clip.master),
    ...effectsOf(clip, first ? 'cut' : clip.transition, next),
  }
}

/** Every clip of the sequence as the join takes it, each transition split between the two clips it joins. */
export function exportInputs(clips: SequenceClip[]): ExportInput[] {
  return clips.map((clip, i) => clipExportInput(clip, clips[i + 1]?.transition ?? 'cut', i === 0))
}

function effectsOf(clip: SequenceClip, into: Transition, next: Transition): Partial<ExportInput> {
  const { look } = clip
  const out: Partial<ExportInput> = {}
  if (hasColor(look)) out.lut = base64Url(buildLut(look))
  if (look.sharp > 0) out.sharpen = look.sharp
  if (look.vig > 0) out.vignette = look.vig
  if (look.blur > 0) out.blur = look.blur
  const fades = fadesOf(into, next)
  if (fades.in > 0) Object.assign(out, { fade_in: fades.in, fade_in_white: fades.inWhite })
  if (fades.out > 0) Object.assign(out, { fade_out: fades.out, fade_out_white: fades.outWhite })
  return out
}

/** The half of each transition that falls on the clip. */
export function fadesOf(into: Transition, next: Transition) {
  const dip = (kind: Transition) => (kind === 'cut' ? 0 : TRANSITION_SECONDS)
  return {
    in: dip(into),
    inWhite: into === 'flash',
    out: dip(next),
    outWhite: next === 'flash',
  }
}

export const sameCrop = (a: Crop, b: Crop) => a.x === b.x && a.y === b.y && a.width === b.width && a.height === b.height

/** The crop after dragging the frame (`move`) or one of its edges or corners by a source-pixel delta. */
export function dragCrop(
  frame: { width: number; height: number },
  start: Crop,
  mode: string,
  dx: number,
  dy: number,
  ratio: number | null,
): Crop {
  let { x, y, width, height } = start
  const min = 32
  if (mode === 'move') {
    x = Math.min(Math.max(0, x + dx), frame.width - width)
    y = Math.min(Math.max(0, y + dy), frame.height - height)
  } else {
    if (mode.includes('e')) width = Math.max(min, Math.min(frame.width - x, width + dx))
    if (mode.includes('s')) height = Math.max(min, Math.min(frame.height - y, height + dy))
    if (mode.includes('w')) {
      const nx = Math.min(Math.max(0, x + dx), x + width - min)
      width += x - nx
      x = nx
    }
    if (mode.includes('n')) {
      const ny = Math.min(Math.max(0, y + dy), y + height - min)
      height += y - ny
      y = ny
    }
  }
  if (ratio && mode !== 'move') {
    // A locked shape: the corner or edge opposite the one in hand stays put, and the axis that moved more leads.
    const west = mode.includes('w')
    const north = mode.includes('n')
    const anchorX = west ? start.x + start.width : start.x
    const anchorY = north ? start.y + start.height : start.y
    const maxWidth = west ? anchorX : frame.width - anchorX
    const maxHeight = north ? anchorY : frame.height - anchorY
    const across = mode.includes('e') || west
    const down = mode.includes('s') || north
    const byWidth = across && (!down || Math.abs(dx) >= Math.abs(dy) * ratio)
    const wanted = byWidth ? start.width + (west ? -dx : dx) : (start.height + (north ? -dy : dy)) * ratio
    width = Math.round(Math.min(maxWidth, maxHeight * ratio, Math.max(min, wanted)))
    height = Math.min(maxHeight, Math.round(width / ratio))
    x = west ? anchorX - width : anchorX
    y = north ? anchorY - height : anchorY
  }
  return { x: Math.round(x), y: Math.round(y), width: Math.round(width), height: Math.round(height) }
}

/** A crop as the same share of another frame, so a frame placed on one clip lands in the same place on every clip. */
export function scaleCrop(crop: Crop, from: { width: number; height: number }, to: { width: number; height: number }): Crop {
  if (!from.width || !from.height || (from.width === to.width && from.height === to.height)) return crop
  const sx = to.width / from.width
  const sy = to.height / from.height
  const width = Math.min(to.width, Math.max(1, Math.round(crop.width * sx)))
  const height = Math.min(to.height, Math.max(1, Math.round(crop.height * sy)))
  return {
    x: Math.min(Math.max(0, Math.round(crop.x * sx)), to.width - width),
    y: Math.min(Math.max(0, Math.round(crop.y * sy)), to.height - height),
    width,
    height,
  }
}

/** A clip joining the sequence takes the look the others already have: one colour and effects, and one crop. */
export function inheritLook(clip: SequenceClip, reference: SequenceClip | undefined): SequenceClip {
  if (!reference) return clip
  return { ...clip, look: reference.look, aspect: reference.aspect, crop: scaleCrop(reference.crop, reference, clip) }
}

/** True when the clip has been changed from the file as it arrived: closing would throw an edit away. */
export function isEdited(clip: SequenceClip): boolean {
  const whole = clip.parts.length === 1 && clip.parts[0][0] <= 0.001 && clip.parts[0][1] >= clip.duration - 0.001
  const cropped = clip.crop.width > 0 && (clip.crop.width < clip.width || clip.crop.height < clip.height)
  const dressed = !isPlain(clip.look) || clip.transition !== 'cut'
  // Solo only auditions the preview, so it alone does not make a clip edited; a mute, a source level,
  // or the overall level is saved.
  const levelled = audioIsEdited(clip.audio, clip.volumes, clip.muted, clip.master)
  return !!clip.timelineTrimmed || !whole || cropped || dressed || levelled || clip.speed !== 1
}

/** True while a clip whose mix was made from the backup copy should play that mix as recorded: no level,
 *  mute or overall level has changed and no track is listened to alone (audio.ts). */
export function playsAsRecorded(clip: Pick<SequenceClip, 'audio' | 'volumes' | 'muted' | 'master' | 'solo'>): boolean {
  const edited = audioIsEdited(clip.audio, clip.volumes, clip.muted, clip.master)
  return backupPlaysAsRecorded(audioLayout(clip.audio), edited, clip.solo)
}

export function editedCount(clips: SequenceClip[]): number {
  return clips.filter(isEdited).length
}

/** One kept part of one clip, placed on the sequence: what the timeline draws as a block. */
export interface Block {
  clip: number
  part: number
  /** Source seconds. */
  from: number
  to: number
  /** Sequence seconds. */
  start: number
  length: number
}

export function blocksOf(clips: SequenceClip[]): Block[] {
  const blocks: Block[] = []
  let start = 0
  clips.forEach((clip, index) => {
    clip.parts.forEach(([from, to], part) => {
      const length = Math.max(0, to - from) / speedOf(clip)
      blocks.push({ clip: index, part, from, to, start, length })
      start += length
    })
  })
  return blocks
}

/** Everything about a piece but its parts, id and incoming transition: equal pieces can be one clip again. */
const editsOf = (clip: SequenceClip) =>
  JSON.stringify([clip.path, clip.timelineSession, clip.timelineTrimmed, clip.speed, clip.aspect, clip.crop, clip.volumes, clip.muted, clip.solo, clip.master, clip.look])

/** Moves one block (a kept part) to the place of another, within its clip or past other clips. The engine reads
 *  one input's parts in source order, so a part moved out of order becomes a clip of its own; neighbours that are
 *  in order again are joined back. `to` is the block's place once it has been lifted out. */
export function moveBlock(clips: SequenceClip[], from: number, to: number): { clips: SequenceClip[]; clip: number; part: number } | null {
  const origins = new Map<SequenceClip, { clip: SequenceClip; part: number }>()
  const pieces = clips.flatMap((clip) =>
    clip.parts.map((part, i): SequenceClip => {
      const piece = { ...clip, parts: [part], active: 0, transition: i === 0 ? clip.transition : 'cut' }
      origins.set(piece, { clip, part: i })
      return piece
    }))
  if (from === to || from < 0 || to < 0 || from >= pieces.length || to >= pieces.length) return null
  const [moved] = pieces.splice(from, 1)
  pieces.splice(to, 0, moved)

  const next: SequenceClip[] = []
  const members: SequenceClip[][] = []
  const ids = new Set<string>()
  let found = { clip: 0, part: 0 }
  for (const piece of pieces) {
    const last = next[next.length - 1]
    if (last && piece.transition === 'cut' && piece.parts[0][0] >= last.parts[last.parts.length - 1][1] - 1e-6 && editsOf(last) === editsOf(piece)) {
      last.parts.push(piece.parts[0])
      members[members.length - 1].push(piece)
    } else {
      const base = pathKey(piece.path)
      let id = base
      for (let n = 2; ids.has(id); n++) id = `${base}#${n}`
      ids.add(id)
      next.push({ ...piece, id, parts: [piece.parts[0]] })
      members.push([piece])
    }
    if (piece === moved) found = { clip: next.length - 1, part: next[next.length - 1].parts.length - 1 }
  }
  next.forEach((clip, i) => {
    if (i === found.clip) return
    const active = members[i].findIndex((piece) => {
      const origin = origins.get(piece)!
      return origin.part === origin.clip.active
    })
    clip.active = Math.max(0, active)
  })
  next[found.clip].active = found.part
  return { clips: next, ...found }
}

/** Where a dragged block would land: how many of the other blocks have their middle before `time`, measured
 *  on the blocks' original positions; the dragged block does not count but its length still advances `start`. */
export function dropSlot(lengths: number[], from: number, time: number): number {
  let start = 0
  let slot = 0
  lengths.forEach((length, i) => {
    if (i !== from && time > start + length / 2) slot++
    start += length
  })
  return slot
}
