// How a save is shaped by where it is headed, and about how large it comes out: the engine's own rules (export_plan and
// export_video_kbps in src/engine/media_math.cpp), worked here so the Export tab can say it before the press.

import { isPlain } from './look.ts'
import { keptLength } from './segments.ts'
import { sequenceLength, type SequenceClip } from './sequence.ts'
import { localNumber, trf } from './l10n.ts'

export type MakeFor = 'original' | 'discord' | 'shorts'
export const DISCORD_BYTES = 20 * 1024 * 1024
const AUDIO_KBPS = 160 // the engine's AAC rate per track

interface Size { width: number; height: number }

export interface ExportShape {
  /** The forced output size; null keeps the picture's own. */
  size: Size | null
  fill_blur?: boolean
  video_kbps?: number
  audio_kbps?: number
}

const cropped = (clip: SequenceClip) => clip.crop.width > 0 && (clip.crop.width < clip.width || clip.crop.height < clip.height)

/** A join is written at the first clip's own size unless it is told another, so its crop has to be said. */
const joinSize = (clips: SequenceClip[], frame: Size): Size | null =>
  clips.length > 1 && cropped(clips[0]) ? { width: Math.floor(frame.width / 2) * 2, height: Math.floor(frame.height / 2) * 2 } : null

/** Shorts is tall on a blurred fill, Discord is sized to its limit (under 200 kbit/s it is too long for it), and the
 *  original takes the chosen size. `frame` is the first clip's kept picture. */
export function exportShape(makeFor: MakeFor, clips: SequenceClip[], chosen: Size | null, frame: Size): ExportShape {
  if (makeFor === 'shorts') return { size: { width: 1080, height: 1920 }, fill_blur: true }
  if (makeFor !== 'discord') return { size: chosen }
  const size = frame.height > 720 ? { width: Math.round((frame.width * 720) / frame.height / 2) * 2, height: 720 } : joinSize(clips, frame)
  const tracks = Math.max(1, clips[0]?.audio.length ?? 0)
  return { size, video_kbps: Math.floor((DISCORD_BYTES * 8 * 0.9) / sequenceLength(clips) / 1000) - 96 * tracks, audio_kbps: 96 }
}

/** The forced output size for the chosen resolution, which never makes the kept frame larger; null keeps the picture's own. */
export function exportSize(clips: SequenceClip[], frame: Size, resolution: string): Size | null {
  const height = resolution === 'original' ? 0 : Number(resolution)
  return height && height < frame.height
    ? { width: Math.round((frame.width * height) / frame.height / 2) * 2, height }
    : joinSize(clips, frame)
}

/** About how many bytes the save comes to. An encoder spends less on easy footage, so it is a guide, not a promise.
 *  `tonemapped`: HDR footage saved as SDR. */
export function estimateBytes(clips: SequenceClip[], shape: ExportShape, quality: number, tonemapped: boolean): number {
  const first = clips[0]
  if (!first) return 0
  const held = shape.video_kbps
  // One clip with one kept part and nothing changed in its picture is copied, not encoded.
  if (clips.length === 1 && !shape.size && !held && !(quality > 0) && !tonemapped && !cropped(first) && first.parts.length === 1 && first.speed === 1 && isPlain(first.look))
    return first.duration > 0 ? (first.bytes * keptLength(first.parts)) / first.duration : 0
  const out = shape.size ?? (cropped(first) ? first.crop : first)
  // A join is written at one rate: the highest any of its clips asks for.
  const kbps = held ?? Math.max(...clips.map((clip) => {
    const pixels = Math.max(1, clip.width * clip.height)
    const source = clip.videoKbps || 0.0055 * pixels
    return Math.min(150000, Math.max(500, source * ((out.width * out.height) / pixels) * (quality > 0 ? quality : 1)))
  }))
  const audio = first.audio.length * (shape.audio_kbps ?? AUDIO_KBPS)
  return ((Math.max(0, kbps) + audio) * 1000 / 8) * sequenceLength(clips)
}

export function sizeText(bytes: number): string {
  const mb = bytes / (1024 * 1024)
  if (mb >= 1000) return trf('{n} GB', { n: localNumber((mb / 1024).toFixed(1)) })
  return trf('{n} MB', { n: mb < 10 ? localNumber(mb.toFixed(1)) : Math.round(mb) })
}
