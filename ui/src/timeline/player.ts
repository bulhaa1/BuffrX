// The Timeline preview's player: one MediaSource, one SourceBuffer, one bounded stretch of published
// footage at a time. A seek inside the loaded stretch moves the picture; a seek outside it tears the
// window down and loads the chunks around the new moment. Media more than a minute behind the playhead
// is removed, and a full buffer is answered by loading a smaller window, so a two-hour session never
// costs two hours of RAM. The rules themselves are in lib/timeline/window (tested); this file applies
// them to a <video>.
//
// Segments come from lib/mp4: each chunk's moof+mdat copied with its decode time moved onto the
// session's clock. A chunk's index `startMs` is where it sits, so shifts are self-explanatory; the
// engine's own chunk boundaries are the mapping (no per-packet time mapping yet).
import { codecString, fragmentsBeforeEdge, headerBytes, initBytes, segments, videoSize } from '../lib/mp4.ts'
import { fetchChunkBytes, fetchFinalizedChunkBytes } from '../lib/timeline/chunk-fetch.ts'
import type { TimelineChunk, TimelineSession } from '../lib/timeline/model.ts'
import { evictBeforeMs, GAP_MS, holeJump, seekInside, windowForSeek, type LoadedWindow } from '../lib/timeline/window.ts'
import { isLinux } from '../lib/platform.ts'
import { preferPlaybackCopy } from './capabilities.ts'

export type PlayerState = 'buffering' | 'ready' | 'codec' | 'error' | 'missing' | 'empty' | 'append-failed'

/** Whether the picture is a viewing copy or one is being prepared (src-tauri media.rs). */
export interface FallbackStatus {
  active: boolean
  converting: boolean
  progress: number
  /** The footage is 10-bit and its copy is not: this PC cannot make an HDR copy the page can play. */
  sdr: boolean
}

/** On-demand fragmented copy of one finalized chunk for WebView2 codecs MSE refuses. */
export type TimelineFallback = (
  chunk: TimelineChunk,
  signal: AbortSignal,
  onProgress?: (progress: number) => void,
) => Promise<string>

export interface PlayerOptions {
  /** What the page should draw: preparing, playing, a codec it cannot decode, or no footage. */
  onState?: (state: PlayerState, detail?: string) => void
  /** How far the page got, for the shell's log (`timeline_log`). */
  onLog?: (message: string) => void
  /** Makes a viewing copy only when finalized published footage cannot decode natively. */
  fallback?: TimelineFallback
  /** The same for the chunk the writer still holds: a copy that grows with it. Asked again on every poll, which keeps the
   *  copy going; the answer is the same file until a new copy had to be started. */
  liveCopy?: (file: string) => Promise<string>
  /** Labels the picture while the fallback copy is being made or is on screen. */
  onFallback?: (status: FallbackStatus) => void
}

/** A chunk loaded is out of the buffer once this much media is behind the playhead. */
const KEEP_BEHIND_MS = 60000
/** How near the end of the appended footage a picture needs the decoder fed or ended: some hold 16 frames back. */
const TAIL_SECONDS = 1
/** A seek into a held Live stretch stops this far short of its end: a decoder does not show its final frames. */
export const HELD_END_MS = 250
/** How many chunks one window loads. Four is about half a minute: a rewind starts on the first one. */
const AHEAD_CHUNKS = 4
/** The audio codec every Timeline chunk carries (`timeline.get` only names the picture). */
const AUDIO_CODEC = 'mp4a.40.2'

import { mediaUrl } from './url.ts'
import { tr, trf } from '../lib/l10n.ts'

/**
 * The end of the last complete fragment in a file the writer is still growing; 0 until one lands.
 * lib/mp4 throws on a truncated box by design, so the live reader trims to whole moof+mdat pairs first.
 */
const completePrefix = (bytes: Uint8Array): number => {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength)
  let at = 0
  let end = 0
  while (at + 8 <= bytes.length) {
    let size = view.getUint32(at)
    const type = String.fromCharCode(bytes[at + 4], bytes[at + 5], bytes[at + 6], bytes[at + 7])
    let header = 8
    if (size === 1) {
      if (at + 16 > bytes.length) break
      const large = view.getBigUint64(at + 8)
      if (large > BigInt(Number.MAX_SAFE_INTEGER)) break
      size = Number(large)
      header = 16
    }
    if (size < header || at + size > bytes.length) break
    at += size
    if (type === 'mdat') end = at
  }
  return end
}

/** 10-bit HEVC (Main 10) or AV1, by the codec string. */
const tenBit = (codec: string) => /^(hvc1|hev1)\.2\b|^av01\..*\.10\b/.test(codec)

const quotaExceeded = (error: unknown) => {
  const name = (error as { name?: string } | null)?.name
  return name === 'QuotaExceededError' || String(error).includes('QuotaExceededError')
}

/** Wait for enough media to absorb normal fragment delivery jitter. */
const LIVE_START_BUFFER_SECONDS = 1.5
/** How far behind the newest fragment Live opens and jumps to. A fragment is a keyframe interval, two seconds: opening nearer
 *  than that ran the buffer dry before the next one landed, every time. */
const LIVE_EDGE_SECONDS = 3
/** WebKitGTK can lose a seek that lands while footage is still being appended: `seeked` never comes and the picture stays black.
 *  The same seek asked for again always came back, so one still open after this long, with its footage buffered, is repeated,
 *  each time after twice the wait so a slow decoder gets to finish. */
const SEEK_STALL_MS = 500

/**
 * Live's playback rate for how far the picture is behind the newest fragment, measured right after an
 * append: a little faster (unnoticeable on game footage) from 4 s behind until it is back at 3 s, and a
 * jump past 10 s (a stall, a hidden window), where speeding up would take too long. The thresholds sit
 * above how the edge arrives: in 64 KB writes, which on quiet footage is a step of about 2 s, and a
 * 2-3 s target ran the buffer dry between steps (measured on a still desktop).
 */
export function liveCatchUp(lagSeconds: number, rate: number): { rate: number; jumpTo?: number } {
  if (lagSeconds > 10) return { rate: 1, jumpTo: LIVE_EDGE_SECONDS }
  if (lagSeconds > 4) return { rate: 1.08 }
  if (rate > 1 && lagSeconds > 3) return { rate }
  return { rate: 1 }
}

export class TimelinePlayer {
  private readonly video: HTMLVideoElement
  private readonly options: PlayerOptions
  private session?: TimelineSession
  private loadedWindow?: LoadedWindow
  private sourceBuffer?: SourceBuffer
  private mediaSource?: MediaSource
  private objectUrl?: string
  private controller = new AbortController()
  private queue: Promise<void> = Promise.resolve()
  private generation = 0
  private sequence = 0
  private aheadChunks = AHEAD_CHUNKS
  private quotaRetries = 0
  private following = true
  private closed = false
  /** Session ms up to which buffered media has already been removed. */
  private evictedToMs = 0
  private lastEvictCheck = 0
  /** The window's end that a missing stretch of footage stopped: 0 when nothing is blocking. */
  private gapAfterMs = 0
  private firstFrame?: { generation: number; startedAt: number }
  private askedMs = 0
  private loadedChunks = 0
  /** The chunk a writer holds right now, and what of it has reached the SourceBuffer. */
  private liveFile = ''
  private liveStartMs = 0
  private liveWindowStart = 0
  private liveBytes = new Uint8Array(0)
  private liveFetched = 0
  private liveAppended = 0
  private liveRequested = false
  private liveVersion = 0
  private liveJumpRequested = false
  /** Live is showing a copy of the writer's chunk, because this browser cannot decode the chunk itself. */
  private liveCopying = false
  /** The file Live reads: the writer's chunk, or its copy. */
  private liveSource = ''
  /** The copy of the chunk is whole: its writer has closed it. */
  private liveEnded = false
  /** The footage's own codec, when the browser refused it. */
  private refusedCodec = ''
  private extending = false
  private seekVersion = 0
  private seekTimer?: ReturnType<typeof setTimeout>
  private seekRepeats = 0
  /** When the player last rebuilt itself out of a dead media buffer or element. Once a minute: footage the browser cannot take
   *  would otherwise rebuild for ever. */
  private recoveredAt = Number.NEGATIVE_INFINITY
  /** The init segment and codec the SourceBuffer is decoding with now: a chunk written after an encoder swap or a
   *  rebuild has its own, and its fragments must not be read against the previous one. */
  private initSent?: Uint8Array
  private codecSent = ''
  /** Whether the last chunk append failed, and why: the page shows it and the tick stops asking. */
  appendFailed = false
  appendError = ''
  /** Session review in viewing copies; cleared when the session changes. Live has its own (`liveCopying`). */
  private sdrPreview = false

  constructor(video: HTMLVideoElement, options: PlayerOptions = {}) {
    this.video = video
    this.options = options
    video.addEventListener('loadeddata', this.onFirstFrame)
    if (isLinux()) video.addEventListener('seeking', this.onSeeking)
    video.addEventListener('seeked', this.onSeeked)
    video.addEventListener('timeupdate', this.onTime)
    video.addEventListener('waiting', this.leaveHeld)
    video.addEventListener('play', this.leaveHeld)
    video.addEventListener('waiting', this.onWaiting)
    video.addEventListener('error', this.onElementError)
  }

  /** Where the picture is now, on the session's clock. */
  positionMs(): number {
    if (!this.loadedWindow) return this.session?.availableStartMs ?? 0
    return this.loadedWindow.startMs + this.video.currentTime * 1000
  }

  /** Whether the picture is the writer's own open chunk (Live), whose end is past the published edge. */
  isLive(): boolean {
    return this.liveFile !== ''
  }

  /** The stretch the player holds, for the page's range bar and its seek decision. */
  loaded(): LoadedWindow | undefined {
    return this.loadedWindow
  }

  /**
   * Moves the picture inside the stretch already loaded, for a scrub that is still moving: true when the
   * target is in the loaded window (the page then keeps easing), false when it is not (the page settles
   * with a real `load`, which rebuilds the window around it). No buffering state is reported here: a
   * frame or two of the decoder catching up is the point of the ease.
   */
  seekPreview(targetMs: number, approximate = false): boolean {
    const window = this.loadedWindow
    if (!window || !this.sourceBuffer || this.closed) return false
    if (targetMs < Math.max(window.startMs, this.evictedToMs) || targetMs >= window.endMs) return false
    this.following = false
    if (approximate && this.video.seeking) return true
    const time = this.onLastPicture((targetMs - window.startMs) / 1000)
    if (approximate && typeof this.video.fastSeek === 'function') this.video.fastSeek(time)
    else this.video.currentTime = time
    this.feedTail(time)
    return true
  }

  /** Loads the window around `targetMs` and parks the picture there. */
  load(session: TimelineSession, targetMs: number): Promise<void> {
    this.updateSession(session)
    const id = session.id
    return this.enqueue(() => this.session?.id === id ? this.rebuild(targetMs) : Promise.resolve())
  }

  /** Keep the published range current while Live consumes the writer's separate open chunk. */
  updateSession(session: TimelineSession): void {
    if (this.session && this.session.id !== session.id) this.clearSession()
    this.session = session
    // A held stretch that ran out is stalled, with no time updates: the news of published footage moves it on.
    this.leaveHeld()
  }

  /** Invalidate all work and clear the picture before switching sessions. */
  clearSession(): void {
    this.generation += 1
    this.seekVersion += 1
    this.stopLive()
    this.release()
    this.loadedWindow = undefined
    this.session = undefined
    this.sdrPreview = false
    this.liveCopying = false
    this.refusedCodec = ''
    this.noteFallback(false, false, 0)
  }

  /** Appends published chunks that continue the loaded window while following the live edge. */
  append(chunks: TimelineChunk[]): Promise<void> {
    const id = this.session?.id
    return this.enqueue(async () => {
      if (!this.session || this.session.id !== id) return
      this.session = this.withChunks(chunks)
      if (!this.loadedWindow || !this.sourceBuffer) return
      // A held Live stretch contains part of the chunk that was open. Once that is published longer than what is held,
      // appending what follows would leave a hole: `leaveHeld` reloads from the published footage instead.
      const heldEnd = this.loadedWindow.endMs
      if (this.held() && chunks.some((chunk) => chunk.published && chunk.startMs < heldEnd - GAP_MS && chunk.endMs > heldEnd + GAP_MS)) return
      const generation = this.generation
      try {
        const known = new Set(this.chunksIn(this.loadedWindow).map((chunk) => chunk.file))
        let appendedCount = 0
        // The window reaches a few seconds past the playhead and no further: appending the rest of the
        // session would download footage nobody is about to watch, and the picture would sit behind it.
        // An SDR preview copy is costlier than fetching the engine's finished chunk, so keep at most one
        // chunk ahead of the picture and never convert a run of them in one pass.
        const ahead = this.positionMs() + (this.sdrPreview ? 5000 : 30000)
        for (const chunk of chunks) {
          if (this.sdrPreview && appendedCount >= 1) break
          if (!chunk.published || known.has(chunk.file)) continue
          const stretch: LoadedWindow = this.loadedWindow!
          if (chunk.endMs <= stretch.endMs) continue
          if (chunk.startMs > ahead) break
          if (chunk.startMs > stretch.endMs + GAP_MS) {
            // The writer paused and footage is missing: joining would show a still picture for the gap.
            // Remembered, because `onTime` asks again four times a second and the line would repeat with
            // it; the window stays shut until a chunk past the gap is published.
            if (this.gapAfterMs !== stretch.endMs) {
              this.log(`live edge: a gap before ${Math.round(chunk.startMs)} ms ends the window`)
              this.gapAfterMs = stretch.endMs
            }
            break
          }
          // A chunk that failed is tried again here, because a growth append means footage has landed since:
          // the file may have become readable. Only `onTime` is shut out (see `appendFailed`).
          const appended = await this.appendChunk(chunk)
          if (!appended || generation !== this.generation) return
          appendedCount += 1
          if (this.sdrPreview) this.noteFallback(true, false, 1)
          known.add(chunk.file)
          this.loadedWindow = { ...stretch, endMs: chunk.endMs }
          this.log(`live edge: +${Math.round(chunk.endMs - chunk.startMs)} ms, now ${Math.round(chunk.endMs)} ms`)
        }
      } catch (error) {
        // A seek or a close aborted this fetch on purpose: nothing failed.
        if (generation !== this.generation || this.closed) return
        if (this.sdrPreview && !/\b(404|410)\b/.test(String(error))) {
          this.failFallback(generation, error)
          return
        }
        // A buffer that refused a segment is dead, and a full one stays full: only a new one takes footage again.
        if ((quotaExceeded(error) || /refused a segment|InvalidStateError/.test(String(error))) && this.recover(String(error))) return
        // The tick asks again four times a second; the page hears of one episode once.
        if (!this.appendFailure(error)) return
        // Deleted footage is not a hiccup: the page can offer another moment or a retry.
        if (/\b(404|410)\b/.test(String(error))) this.report(generation, error)
        return
      }
      this.appendWorked()
    })
  }

  /** Moves the picture; outside the loaded window the window is rebuilt around the moment. */
  seek(targetMs: number, resume?: () => boolean): Promise<void> {
    const version = ++this.seekVersion
    const session = this.session
    const wanted = session && Math.min(Math.max(targetMs, session.availableStartMs), session.availableEndMs)
    const stretch = this.loadedWindow
    const ranges = this.sourceBuffer?.buffered
    const seconds = stretch && wanted !== undefined ? (wanted - stretch.startMs) / 1000 : -1
    let buffered = false
    let at = seconds
    if (!this.liveFile && ranges && seekInside(wanted ?? -1, stretch, this.evictedToMs)) {
      at = this.onLastPicture(seconds)
      for (let i = 0; i < ranges.length; i++) {
        if (at >= ranges.start(i) && at < ranges.end(i)) buffered = true
      }
    }
    // Stepping back out of Live stays in the stretch Live holds: a rebuild would drop the chunk the writer still has
    // open and land on published footage, seconds earlier.
    if (this.held() && stretch && ranges?.length) {
      const inside = (targetMs - stretch.startMs) / 1000
      if (targetMs >= this.evictedToMs && inside >= ranges.start(0) && inside <= this.bufferedEnd() - HELD_END_MS / 1000 + 0.001) {
        this.following = false
        this.askedMs = targetMs
        this.video.currentTime = inside
        return Promise.resolve()
      }
    }
    if (buffered && wanted !== undefined && session) {
      if (this.controller.signal.aborted) this.controller = new AbortController()
      this.following = wanted >= session.availableEndMs - 2000
      this.askedMs = wanted
      this.video.currentTime = at
      this.feedTail(at)
      return Promise.resolve()
    }
    if (wanted !== undefined) {
      // Fetching the old window must not hold a new seek behind it in the SourceBuffer queue.
      this.generation += 1
      this.controller.abort()
      // The next append must not inherit the dead signal: it belongs to the seek that is about to start.
      this.controller = new AbortController()
    }
    return this.enqueue(async () => {
      if (version !== this.seekVersion) return
      const session = this.session
      if (!session || this.closed) return
      const wanted = Math.min(Math.max(targetMs, session.availableStartMs), session.availableEndMs)
      this.following = wanted >= session.availableEndMs - 2000
      this.askedMs = wanted
      // An open writer chunk is not part of the published seek window. Rebuild so later published
      // chunks can extend playback normally after the user leaves Live.
      if (this.liveFile) {
        await this.rebuild(wanted, resume)
        return
      }
      this.log(`seek: ${Math.round(wanted)} ms is outside the loaded window; rebuilding`)
      if (!this.loadedWindow) this.aheadChunks = AHEAD_CHUNKS
      await this.rebuild(wanted, resume)
    })
  }

  /** Start a fresh writer stream after a seek or pause, even when the writer is still on the same chunk. */
  startLive(): Promise<void> {
    this.liveRequested = true
    const version = ++this.liveVersion
    this.seekVersion += 1
    // The review's label goes while Live opens; the session's review preference stays for later seeks.
    if (!this.liveFile) this.noteFallback(false, false, 0)
    if (this.liveFile && this.sourceBuffer && this.loadedWindow) {
      // A pause keeps this stream and its buffered frames. Reuse it when Live is requested again.
      // The generation moves first: the abort below is this switch's own doing, so an append still in
      // flight must land in `append`'s guard instead of reporting a read the writer did not cause.
      this.generation += 1
      if (this.firstFrame) this.firstFrame.generation = this.generation
      this.controller.abort()
      this.controller = new AbortController()
      return this.enqueue(async () => {
        if (this.closed || !this.liveRequested || version !== this.liveVersion) return
        this.following = true
        this.liveJumpRequested = true
        if (this.loadedChunks > 0) {
          this.video.currentTime = this.nearEnd(LIVE_EDGE_SECONDS)
          void this.video.play().catch(() => {})
        }
      })
    }
    this.generation += 1
    this.controller.abort()
    this.controller = new AbortController()
    return this.enqueue(async () => {
      if (this.closed || !this.session || !this.liveRequested || version !== this.liveVersion) return
      this.generation += 1
      this.release()
      this.loadedWindow = undefined
      this.following = true
      this.options.onState?.('buffering')
    })
  }

  /** Cancel pending Live work before a pause or seek can be undone by a late fragment. */
  stopLive(): void {
    this.liveRequested = false
    this.liveVersion += 1
    this.following = false
    this.video.playbackRate = 1
  }

  /**
   * Resume the writer's stream after a pause at the position the picture already holds: keep the
   * chunk and its buffered frames, and let the next poll append what has arrived since.
   */
  resumeLive(): void {
    if (!this.liveFile) return
    this.liveRequested = true
    this.following = true
    this.liveJumpRequested = false
  }

  /**
   * Plays the chunk the writer still holds: fetches only the bytes flushed since the last call, trims
   * them to whole fragments, and appends what is new. The first chunk of a live stretch builds the
   * MediaSource; a later one in the same session keeps it and is shifted onto the same clock, so a
   * chunk rotation costs one append, not a reload.
   */
  live(file: string, startMs: number, bytes: number): Promise<void> {
    const version = this.liveVersion
    return this.enqueue(async () => {
      try {
        if (this.liveFile && file !== this.liveFile) {
          await this.updateLive(this.liveFile, this.liveStartMs, Number.POSITIVE_INFINITY, version)
          // A copy trails its chunk by a moment: its last fragments are waited for, or a hole is left at the seam.
          for (let i = 0; this.liveCopying && !this.liveEnded && i < 30 && this.liveRequested && version === this.liveVersion; i++) {
            await new Promise((resolve) => setTimeout(resolve, 100))
            await this.updateLive(this.liveFile, this.liveStartMs, Number.POSITIVE_INFINITY, version)
          }
        }
        await this.updateLive(file, startMs, bytes, version)
        // The writer has only just moved to this chunk: it holds too little to start on, and its next fragment is up to
        // two seconds away. The end of the chunk before it is on disk, so Live starts there and runs into this one.
        const before = this.session?.chunks.filter((chunk) => chunk.published && Math.abs(startMs - chunk.endMs) <= GAP_MS).at(-1)
        if (before && this.liveFile === file && !this.loadedChunks && !this.liveCopying && this.liveWindowStart === startMs) {
          this.release()
          await this.updateLive(before.file, before.startMs, Number.POSITIVE_INFINITY, version)
          await this.updateLive(file, startMs, bytes, version)
        }
      } catch (error) {
        if (!this.closed && version === this.liveVersion) throw error
      }
    })
  }

  private async updateLive(file: string, startMs: number, bytes: number, version: number): Promise<void> {
      if (this.closed || !this.session || !this.liveRequested || version !== this.liveVersion) return
      if (file !== this.liveFile) {
        const first = this.liveFile === ''
        if (first) {
          this.release()
          this.controller = new AbortController()
          this.generation += 1
          this.sequence = 0
          this.liveWindowStart = startMs
          this.following = true
          this.askedMs = startMs
          if (this.liveCopying) this.noteFallback(true, true, 0)
        }
        this.liveFile = file
        this.liveStartMs = startMs
        this.readFrom(file)
        this.log(`live: ${first ? 'opening' : 'next chunk'} ${file} at ${Math.round(startMs)} ms`)
      }
      const generation = this.generation
      if (this.liveCopying && bytes !== Number.POSITIVE_INFINITY) {
        let copy: string
        try {
          copy = await this.options.liveCopy!(file)
        } catch (error) {
          if (!this.closed && this.liveRequested && version === this.liveVersion) {
            this.fail(generation, 'codec', trf('This footage cannot play live in the preview ({n}). The footage can still be saved.', { n: String(error) }))
          }
          return
        }
        if (this.closed || generation !== this.generation || !this.liveRequested || version !== this.liveVersion) return
        if (copy !== this.liveSource) {
          // A copy started again after a pause begins near the edge, past what the buffer holds.
          if (this.sourceBuffer && this.liveSource !== file) this.liveJumpRequested = true
          this.readFrom(copy)
        }
        bytes = Number.POSITIVE_INFINITY  // the copy's size is not the chunk's
      }
      if (bytes > this.liveFetched) {
        const tail = await fetchChunkBytes(mediaUrl(this.liveSource), this.controller.signal, fetch, this.liveFetched).catch(
          (error: unknown) => {
            if (!this.liveRequested || version !== this.liveVersion) return undefined
            if (bytes === Number.POSITIVE_INFINITY && /\b416\b/.test(String(error))) return undefined
            this.report(generation, error)
            return undefined
          },
        )
        if (!tail || !tail.length || generation !== this.generation || !this.liveRequested || version !== this.liveVersion) return
        const grown = new Uint8Array(this.liveBytes.length + tail.length)
        grown.set(this.liveBytes, 0)
        grown.set(tail, this.liveBytes.length)
        this.liveBytes = grown
        this.liveFetched += tail.length
      }
      const whole = completePrefix(this.liveBytes)
      // A finished file ends with its index of fragments, which nothing being written has.
      this.liveEnded = String.fromCharCode(...this.liveBytes.subarray(-12, -8)) === 'mfro'
      if (!whole) return
      const prefix = this.liveBytes.subarray(0, whole)
      if (!this.sourceBuffer) {
        let codec = ''
        try {
          codec = codecString(initBytes(prefix))
        } catch (error) {
          // The first fragment is not on disk yet: the next tick tries again.
          this.log(`live: the chunk is not readable yet (${String(error)})`)
          return
        }
        const mime = `video/mp4; codecs="${codec}, ${AUDIO_CODEC}"`
        if (!MediaSource.isTypeSupported(mime)) {
          if (this.beginLiveCopies(codec)) return await this.updateLive(file, startMs, 0, version)
          this.fail(generation, 'codec', trf('This Timeline footage is encoded in a way the preview cannot decode ({mime}).', { mime }))
          return
        }
        const media = new MediaSource()
        this.objectUrl = URL.createObjectURL(media)
        this.firstFrame = { generation, startedAt: performance.now() }
        this.video.src = this.objectUrl
        await new Promise<void>((resolve) => {
          media.addEventListener('sourceopen', () => resolve(), { once: true })
          this.controller.signal.addEventListener('abort', () => resolve(), { once: true })
        })
        if (this.closed || generation !== this.generation || !this.liveRequested || version !== this.liveVersion) return
        this.sourceBuffer = media.addSourceBuffer(mime)
        // Only the newest seconds are played. The rest of a long chunk is hundreds of MB, more than the buffer takes.
        this.liveAppended = fragmentsBeforeEdge(prefix, LIVE_EDGE_SECONDS)
      }
      // The first fragment of the stream, and the first of every rotated chunk whose headers changed (an encoder swap).
      if (!(await this.ensureInit(prefix, generation))) return
      if (this.closed || generation !== this.generation || !this.liveRequested || version !== this.liveVersion) return
      const parts = segments(prefix, this.liveStartMs - this.liveWindowStart, this.sequence, this.liveAppended)
      for (const part of parts) {
        await this.push(part.bytes, generation)
        if (!this.sourceBuffer) return
        this.liveAppended += 1
        this.sequence += 1
        if (!this.liveRequested || version !== this.liveVersion) return
      }
      if (parts.length) {
        // Keep the init and what is not appended yet, nothing more. The open chunk grows to hundreds of
        // MB, and copying and re-parsing all of it on every poll got slower the longer Live ran. The header is kept as the file wrote it:
        // the hidden init no longer names the extra audio tracks, and the next fragment's trafs for them would be refused.
        const init = headerBytes(prefix)
        const rest = this.liveBytes.subarray(whole)
        const kept = new Uint8Array(init.length + rest.length)
        kept.set(init, 0)
        kept.set(rest, init.length)
        this.liveBytes = kept
        this.liveAppended = 0
      }
      const end = this.liveWindowStart + this.bufferedEnd() * 1000
      this.loadedWindow = { startMs: this.liveWindowStart, endMs: end, firstChunk: 0, startsInGap: false }
      const from = this.sourceBuffer.buffered.length ? this.sourceBuffer.buffered.start(0) : 0
      const enough = this.bufferedEnd() - from >= LIVE_START_BUFFER_SECONDS
      if (this.liveJumpRequested && enough) {
        this.video.currentTime = this.nearEnd(LIVE_EDGE_SECONDS)
        this.liveJumpRequested = false
      }
      if (this.loadedChunks === 0 && enough) {
        this.loadedChunks = 1
        this.evictedToMs = this.liveWindowStart + from * 1000
        this.lastEvictCheck = 0
        this.video.currentTime = this.nearEnd(LIVE_EDGE_SECONDS)
        if (this.liveCopying) this.noteFallback(true, false, 1)
        this.onFirstFrame()
        if (generation !== this.generation) return
        void this.video.play().catch(() => {})
        this.log(`live: playing ${Math.round((end - this.liveWindowStart) / 1000)} s buffered`)
      }
      // Reaching the buffered edge can pause the element. New fragments should resume Live; an
      // explicit user pause leaves Live and therefore stops calling this method.
      if (this.loadedChunks > 0 && this.following && this.video.paused) void this.video.play().catch(() => {})
      if (this.loadedChunks > 0 && this.following && !this.video.paused) {
        // Stay close to the edge: without this the picture drifted to 3-4 s behind and stayed there.
        const lag = this.bufferedEnd() - this.video.currentTime
        const step = liveCatchUp(lag, this.video.playbackRate)
        if (step.jumpTo !== undefined) {
          this.video.currentTime = this.nearEnd(step.jumpTo)
          this.log(`live: ${lag.toFixed(1)} s behind; jumped to the edge`)
        }
        this.video.playbackRate = step.rate
      }
  }

  /** Live reads `source` from its first byte. */
  private readFrom(source: string): void {
    this.liveSource = source
    this.liveEnded = false
    this.liveBytes = new Uint8Array(0)
    this.liveFetched = 0
    this.liveAppended = 0
  }

  /** The browser refused the writer's own chunk: Live reopens on a copy of it. False when there is no copy to be had. */
  private beginLiveCopies(codec: string): boolean {
    if (this.liveCopying || !this.options.liveCopy || this.closed) return false
    this.liveCopying = true
    this.refusedCodec = codec
    this.log(`live: ${codec} cannot play here; following a copy`)
    this.generation += 1
    this.release()
    this.controller = new AbortController()
    this.loadedWindow = undefined
    this.noteFallback(true, true, 0)
    this.options.onState?.('buffering')
    return true
  }

  /** `seconds` before the end of the buffer, inside its newest stretch: Live can open in the middle of a chunk. */
  private nearEnd(seconds: number): number {
    const ranges = this.sourceBuffer?.buffered
    if (!ranges?.length) return 0
    return Math.max(ranges.start(ranges.length - 1), ranges.end(ranges.length - 1) - seconds)
  }

  /** Stops the picture, aborts fetches, drops the buffers and releases the object URL. */
  close(): void {
    if (this.closed) return
    this.closed = true
    this.generation += 1
    this.controller.abort()
    this.video.removeEventListener('loadeddata', this.onFirstFrame)
    this.video.removeEventListener('seeking', this.onSeeking)
    this.video.removeEventListener('seeked', this.onSeeked)
    this.video.removeEventListener('timeupdate', this.onTime)
    this.video.removeEventListener('waiting', this.leaveHeld)
    this.video.removeEventListener('play', this.leaveHeld)
    this.video.removeEventListener('waiting', this.onWaiting)
    this.video.removeEventListener('error', this.onElementError)
    this.release()
    this.log('closed')
  }

  // The window is built here; every public method reaches it through the queue, so two appends can
  // never interleave on one SourceBuffer.
  private async rebuild(targetMs: number, resume?: () => boolean): Promise<void> {
    if (this.closed) return
    const session = this.session
    if (!session) return
    this.generation += 1
    const generation = this.generation
    const startedAt = performance.now()
    this.release()
    this.controller = new AbortController()
    const usingFallback = this.sdrPreview
    this.noteFallback(usingFallback, true, 0)
    // A viewing copy converts one chunk at a time; native playback keeps its wider seek window.
    const stretch = windowForSeek(session.chunks, targetMs, usingFallback ? 1 : this.aheadChunks)
    if (stretch.firstChunk < 0) {
      this.loadedWindow = undefined
      this.options.onState?.('empty')
      return
    }
    this.loadedWindow = stretch
    this.evictedToMs = stretch.startMs
    this.gapAfterMs = 0
    this.sequence = 0
    this.loadedChunks = 0
    this.askedMs = Math.min(Math.max(targetMs, session.availableStartMs), session.availableEndMs)
    this.options.onState?.('buffering')
    this.log(
      `open: chunks from ${stretch.firstChunk}, ${Math.round(stretch.startMs)}-${Math.round(stretch.endMs)} ms` +
        `${stretch.startsInGap ? ' (the seek landed in a gap)' : ''}${usingFallback ? ' (viewing copy)' : ''}`,
    )
    const chunks = this.chunksIn(stretch)
    if (chunks.length === 0) {
      this.options.onState?.('empty')
      return
    }
    // The planned window may include files still being fetched. Only completed appends are seekable.
    this.loadedWindow = { ...stretch, endMs: stretch.startMs }
    let firstFile: Uint8Array
    try {
      firstFile = await this.bytes(chunks[0], generation)
    } catch (error) {
      if (generation !== this.generation || this.closed) return
      if (usingFallback) this.failFallback(generation, error)
      else this.report(generation, error)
      return
    }
    if (generation !== this.generation) return
    let codec: string
    try {
      codec = codecString(initBytes(firstFile))
    } catch (error) {
      this.fail(generation, 'error', trf('This Timeline footage could not be read by the preview ({n}). The footage can still be saved.', { n: String(error) }))
      return
    }
    // The parser names the picture; Timeline chunks always carry one AAC track beside it.
    const mime = `video/mp4; codecs="${codec}, ${AUDIO_CODEC}"`
    if (typeof MediaSource === 'undefined' || !MediaSource.isTypeSupported(mime)) {
      if (!usingFallback && this.options.fallback && !this.closed) {
        await this.beginFallbackRebuild(targetMs, resume, codec)
        return
      }
      this.fail(
        generation,
        'codec',
        usingFallback
          ? trf('The preview copy still cannot play in this preview ({mime}). The footage can still be saved.', { mime })
          : trf('This codec cannot play in the preview ({mime}). The footage can still be saved.', { mime }),
      )
      return
    }
    if (!usingFallback && this.options.fallback && !this.closed) {
      const size = videoSize(initBytes(firstFile))
      const copy = await preferPlaybackCopy(codec, this.session?.hdr === true, {
        width: size.width,
        height: size.height,
        bitrate: 12000000,
        framerate: 60,
        signal: this.controller.signal,
      })
      if (generation !== this.generation || this.closed) return
      if (copy) {
        await this.beginFallbackRebuild(targetMs, resume, codec, 'decodes slowly on this PC')
        return
      }
    }
    const mediaSource = new MediaSource()
    this.objectUrl = URL.createObjectURL(mediaSource)
    this.firstFrame = { generation, startedAt }
    const opened = new Promise<void>((resolve) => {
      mediaSource.addEventListener('sourceopen', () => resolve(), { once: true })
      this.controller.signal.addEventListener('abort', () => resolve(), { once: true })
    })
    this.video.src = this.objectUrl
    this.mediaSource = mediaSource
    await opened
    if (generation !== this.generation) return
    let buffer: SourceBuffer
    try {
      buffer = mediaSource.addSourceBuffer(mime)
    } catch (error) {
      if (!usingFallback && this.options.fallback && !this.closed) {
        this.log(`the browser refused the footage: ${String(error)}`)
        await this.beginFallbackRebuild(targetMs, resume, codec)
        return
      }
      this.fail(
        generation,
        'error',
        usingFallback
          ? trf('The preview copy still cannot play in this preview ({n}). The footage can still be saved.', { n: String(error) })
          : trf('This codec cannot play in the preview ({n}). The footage can still be saved.', { n: String(error) }),
      )
      return
    }
    this.sourceBuffer = buffer
    try {
      for (const chunk of chunks) {
        const file = chunk === chunks[0] ? firstFile : await this.bytes(chunk, generation)
        if (generation !== this.generation) return
        if (!(await this.ensureInit(file, generation))) return
        const parts = segments(file, chunk.startMs - stretch.startMs, this.sequence)
        this.sequence += parts.length
        for (const part of parts) await this.push(part.bytes, generation)
        this.loadedChunks += 1
        if (generation !== this.generation) return
        this.loadedWindow = { ...stretch, endMs: chunk.endMs }
        // The picture starts on the chunk under the moment asked for; the rest of the window keeps
        // arriving behind it. Waiting for all of it held the first frame back a second or more.
        if (this.loadedChunks === 1) {
          this.seekToLoaded()
          if (resume?.()) void this.video.play().catch(() => {})
        }
      }
    } catch (error) {
      if (generation !== this.generation || this.closed) return
      if (quotaExceeded(error)) {
        // A window that still does not fit is not retried for ever: one chunk is the floor, and after
        // two rounds the footage itself is larger than this decoder's buffer.
        const next = Math.max(1, Math.floor(this.loadedChunks / 2))
        const changed = next < this.aheadChunks
        this.aheadChunks = next
        if (!changed || this.quotaRetries >= 2) {
          this.fail(generation, 'error', tr('This Timeline footage is too large for the preview. The footage can still be saved.'))
          return
        }
        this.quotaRetries += 1
        this.log(`the buffer is full; loading ${this.aheadChunks} chunk(s) after a rebuild`)
        await this.rebuild(this.askedMs, resume)
        return
      }
      if (usingFallback) {
        this.failFallback(generation, error)
        return
      }
      this.fail(generation, 'error', trf('This Timeline footage could not be read by the preview ({n}). The footage can still be saved.', { n: String(error) }))
      return
    }
    this.quotaRetries = 0
    this.appendWorked()
    this.feedTail(this.video.currentTime)
    if (usingFallback) this.noteFallback(true, false, 1)
    this.log(
      `loaded: ${chunks.length} chunk(s) in ${Math.round(performance.now() - startedAt)} ms, ` +
        `${Math.round(this.bufferedEnd() * 1000)} ms buffered`,
    )
  }

  /** The browser refused finalized footage's codec: make viewing copies of this review window. */
  private async beginFallbackRebuild(targetMs: number, resume: (() => boolean) | undefined, codec: string, why = 'cannot play here'): Promise<void> {
    if (this.closed) return
    this.sdrPreview = true
    this.refusedCodec = codec
    this.log(`${codec} ${why}; making viewing copies`)
    this.noteFallback(true, true, 0)
    await this.rebuild(targetMs, resume)
  }

  private noteFallback(active: boolean, converting: boolean, progress: number): void {
    this.options.onFallback?.({
      active,
      converting: active && converting,
      progress: active ? Math.min(1, Math.max(0, progress)) : 0,
      sdr: active && !converting && tenBit(this.refusedCodec) && this.codecSent !== '' && !tenBit(this.codecSent),
    })
  }

  private failFallback(generation: number, error: unknown): void {
    if (generation !== this.generation) return
    this.noteFallback(false, false, 0)
    this.fail(
      generation,
      'error',
      trf('The preview copy could not be made ({n}). The original footage can still be saved.', { n: String(error) }),
    )
  }

  /** Put the playhead on the moment asked for, clamped to what the buffer holds so far. */
  private seekToLoaded(): void {
    const stretch = this.loadedWindow
    if (!stretch) return
    let at = Math.max((this.askedMs - stretch.startMs) / 1000, 0)
    if (this.askedMs <= stretch.endMs) at = this.onLastPicture(at)
    const duration = this.video.duration
    this.video.currentTime = Number.isFinite(duration) ? Math.min(at, duration) : at
  }

  /** The index times a chunk a few ms longer than its media, so the right end of appended footage asks just past the last
   *  picture. That moment is the last picture, not footage still to be loaded: there is none to show past it. */
  private onLastPicture(seconds: number): number {
    const end = this.bufferedEnd()
    return end > 0 && seconds >= end - 0.001 && seconds - end < 0.5 ? Math.max(0, end - 0.04) : seconds
  }

  /** A decoder holds its last frames back until it has what follows, or is told nothing does: a picture asked for near the end
   *  of what is appended stayed blank. Footage of the same run is appended; the end of a run ends the stream, which lets them
   *  out. A later append opens it again. */
  private feedTail(at: number, extend = true): void {
    const stretch = this.loadedWindow
    const session = this.session
    if (!stretch || !session || this.closed || this.liveFile || this.bufferedEnd() - at > TAIL_SECONDS) return
    const follows = session.chunks.some(
      (chunk) => chunk.published && chunk.endMs > stretch.endMs && chunk.startMs <= stretch.endMs + GAP_MS,
    )
    if (follows) {
      if (extend) void this.append(session.chunks)
      return
    }
    const generation = this.generation
    void this.enqueue(async () => {
      const source = this.mediaSource
      if (generation === this.generation && source?.readyState === 'open' && !this.sourceBuffer?.updating) source.endOfStream()
    })
  }

  /** Where the buffer ends, in seconds: MSE reports `duration` as Infinity until the stream ends. */
  private bufferedEnd(): number {
    const ranges = this.sourceBuffer?.buffered
    return ranges && ranges.length ? ranges.end(ranges.length - 1) : 0
  }

  private chunksIn(window: LoadedWindow): TimelineChunk[] {
    const chunks = this.session?.chunks ?? []
    const inside = chunks.filter((chunk) => chunk.published && chunk.startMs < window.endMs && chunk.endMs > window.startMs)
    inside.sort((a, b) => a.startMs - b.startMs)
    return inside
  }

  private withChunks(chunks: TimelineChunk[]): TimelineSession {
    const session = this.session!
    let start = Number.POSITIVE_INFINITY
    let end = 0
    for (const chunk of chunks) {
      if (!chunk.published) continue
      start = Math.min(start, chunk.startMs)
      end = Math.max(end, chunk.endMs)
    }
    return {
      ...session,
      chunks,
      availableStartMs: Number.isFinite(start) ? start : session.availableStartMs,
      availableEndMs: end || session.availableEndMs,
    }
  }

  private async appendChunk(chunk: TimelineChunk): Promise<boolean> {
    const stretch = this.loadedWindow!
    const generation = this.generation
    // A chunk that is gone (retention, an erase, a delete the writer retried) must be named, never left
    // as a player that waits for a fetch that will not finish: `append` reports it once per episode.
    const file = await this.bytes(chunk, generation)
    if (generation !== this.generation) return false
    if (!(await this.ensureInit(file, generation))) return false
    const parts = segments(file, chunk.startMs - stretch.startMs, this.sequence)
    if (parts.length === 0) return false
    this.sequence += parts.length
    for (const part of parts) await this.push(part.bytes, generation)
    return generation === this.generation
  }

  /**
   * Bytes for one finalized chunk. Native review reads the engine's own chunk; review in copies
   * asks for a cached fragmented copy of that chunk first. The copy is used only when the page gave
   * a fallback maker and only on this finalized review path, never for Live's writer chunk.
   */
  private async bytes(chunk: TimelineChunk, generation: number): Promise<Uint8Array> {
    if (!this.sdrPreview) return fetchFinalizedChunkBytes(mediaUrl(chunk.file), this.controller.signal)
    const prepare = this.options.fallback
    if (!prepare) throw new Error('the preview copy is not available')
    this.noteFallback(true, true, 0)
    const signal = this.controller.signal
    const output = await new Promise<string>((resolve, reject) => {
      let settled = false
      const finish = (action: () => void) => {
        if (settled) return
        settled = true
        signal.removeEventListener('abort', onAbort)
        action()
      }
      const onAbort = () =>
        finish(() => reject(Object.assign(new Error('the preview copy was cancelled'), { name: 'AbortError' })))
      signal.addEventListener('abort', onAbort, { once: true })
      if (signal.aborted) {
        onAbort()
        return
      }
      Promise.resolve(
        prepare(chunk, signal, (value) => {
          if (!this.closed && generation === this.generation) this.noteFallback(true, true, value)
        }),
      ).then(
        (path) => finish(() => resolve(path)),
        (error) => finish(() => reject(error)),
      )
    })
    if (generation !== this.generation || this.closed) throw new Error('the preview copy was replaced')
    this.log(`viewing copy: ${Math.round(chunk.endMs - chunk.startMs)} ms chunk ready`)
    return fetchFinalizedChunkBytes(mediaUrl(output), signal)
  }

  /**
   * Hands the SourceBuffer this file's init segment when it is not the one it already decodes with: the first chunk of
   * a stream, and a chunk written after an encoder swap or a rebuild (new parameter sets, a new size, a new codec).
   * A new codec needs `changeType`; where the browser cannot change, or cannot play it, the page is told and false is
   * returned so nothing of that chunk is appended against the wrong headers.
   */
  private async ensureInit(file: Uint8Array, generation: number): Promise<boolean> {
    const init = initBytes(file)
    const sent = this.initSent
    if (sent && sent.length === init.length && sent.every((byte, i) => byte === init[i])) return true
    const codec = codecString(init)
    const buffer = this.sourceBuffer
    if (!buffer || generation !== this.generation) return false
    if (this.codecSent && codec !== this.codecSent) {
      const mime = `video/mp4; codecs="${codec}, ${AUDIO_CODEC}"`
      if (typeof buffer.changeType !== 'function' || !MediaSource.isTypeSupported(mime)) {
        // The recording's codec was changed while it ran. The rest of it can still be seen as copies.
        if (this.liveFile && this.beginLiveCopies(codec)) return false
        if (!this.liveFile && !this.sdrPreview && this.options.fallback) {
          const wasPlaying = !this.video.paused
          void this.enqueue(async () => {
            if (generation === this.generation) await this.beginFallbackRebuild(this.positionMs(), () => wasPlaying, codec)
          })
          return false
        }
        this.fail(generation, 'codec', trf('The footage changes to a codec the preview cannot switch to here ({mime}). The footage can still be saved.', { mime }))
        return false
      }
      this.log(`codec changes to ${codec}`)
      buffer.changeType(mime)
    }
    await this.push(init, generation)
    if (generation !== this.generation) return false
    if (sent) this.log('new stream headers: the init segment is appended again')
    this.initSent = init
    this.codecSent = codec
    return true
  }

  private push(bytes: Uint8Array, generation: number): Promise<void> {
    return new Promise<void>((resolve, reject) => {
      const buffer = this.sourceBuffer
      if (!buffer || generation !== this.generation) return resolve()
      const signal = this.controller.signal
      if (signal.aborted) return reject(new Error('the media buffer was replaced'))
      const cleanup = () => {
        buffer.removeEventListener('updateend', done)
        buffer.removeEventListener('error', failed)
        signal.removeEventListener('abort', aborted)
      }
      const done = () => {
        cleanup()
        resolve()
      }
      const failed = () => {
        cleanup()
        reject(new Error('the media buffer refused a segment'))
      }
      // A seek or a close lets go of the buffer. `updateend` may never come for an append that was
      // abandoned, and the queue would wait on it forever: the abort is the answer.
      const aborted = () => {
        cleanup()
        reject(new Error('the media buffer was replaced'))
      }
      buffer.addEventListener('updateend', done)
      buffer.addEventListener('error', failed)
      signal.addEventListener('abort', aborted, { once: true })
      try {
        buffer.appendBuffer(bytes as unknown as BufferSource)
      } catch (error) {
        cleanup()
        reject(error)
      }
    })
  }

  // One removal every second of playback at most; `SourceBuffer.remove` is asynchronous and a call
  // per frame would queue work the decoder cannot use. A removal the browser refuses costs a rebuild.
  /** A playing picture that reached a short hole in the buffer (an encoder swap's seam) moves to the footage after it: the element
   *  itself would sit on its last frame, unpaused, for good. A longer hole is the page's, which says why there is no picture. */
  private onWaiting = () => this.stepHole(true)

  private stepHole(stalled = false): void {
    const ranges = this.sourceBuffer?.buffered
    if (this.closed || !ranges || this.video.paused || this.video.seeking) return
    const spans: [number, number][] = []
    for (let i = 0; i < ranges.length; i++) spans.push([ranges.start(i), ranges.end(i)])
    const to = holeJump(spans, this.video.currentTime, undefined, stalled)
    if (to === null) return
    this.log(`stepped over a ${Math.round((to - this.video.currentTime) * 1000)} ms hole in the buffer`)
    this.video.currentTime = to
  }

  /** Live was left but its stretch is still on screen. */
  held(): boolean {
    return this.liveFile !== '' && !this.liveRequested
  }

  /** Playing to the end of a held stretch carries on from the published footage, once that reaches past it. */
  private leaveHeld = () => {
    const stretch = this.loadedWindow
    if (!this.held() || !stretch || !this.session || this.video.paused || this.bufferedEnd() - this.video.currentTime > 2) return
    const at = stretch.startMs + this.video.currentTime * 1000
    if (this.session.availableEndMs <= stretch.endMs) return
    this.liveFile = ''
    this.generation += 1
    this.controller.abort()
    this.controller = new AbortController()
    const version = ++this.seekVersion
    void this.enqueue(async () => {
      if (version === this.seekVersion && !this.closed) await this.rebuild(at, () => true)
    })
  }

  private onTime = () => {
    this.leaveHeld()
    const stretch = this.loadedWindow
    if (!stretch || !this.sourceBuffer || this.video.paused) return
    this.stepHole()
    const now = stretch.startMs + this.video.currentTime * 1000
    // A gap that already ended this window is not asked about again until a chunk past it appears.
    const blocked = this.gapAfterMs > 0 && !!this.session && !this.session.chunks.some((chunk) => chunk.startMs > this.gapAfterMs)
    const extensionLead = this.sdrPreview ? 5000 : 15000
    if (!blocked && !this.appendFailed && !this.liveFile && !this.extending && this.session && stretch.endMs - now < extensionLead) {
      this.extending = true
      void this.append(this.session.chunks).finally(() => { this.extending = false })
    }
    // Playing into the end of a run ends the stream too: without it the picture stalls just short of the end, and `ended`
    // (a clip's loop, the next run) never comes.
    if (!this.appendFailed && this.mediaSource?.readyState === 'open') this.feedTail(this.video.currentTime, false)
    if (now - this.lastEvictCheck < 1000) return
    this.lastEvictCheck = now
    const before = evictBeforeMs(now, KEEP_BEHIND_MS)
    if (before <= this.evictedToMs + 1000) return
    const target = Math.min(before, now - 1000)
    const from = (target - stretch.startMs) / 1000
    if (!Number.isFinite(from) || from <= 0.5) return
    this.evictedToMs = target
    const buffer = this.sourceBuffer
    void this.enqueue(async () => {
      if (this.sourceBuffer !== buffer || !this.sourceBuffer) return
      try {
        await this.remove(0, from)
        this.log(`evicted up to ${Math.round(target)} ms, ${Math.round(now - target)} ms behind the playhead`)
      } catch (error) {
        this.log(`eviction failed (${String(error)}); rebuilding`)
        await this.rebuild(now)
      }
    })
  }

  private remove(from: number, to: number): Promise<void> {
    return new Promise<void>((resolve, reject) => {
      const buffer = this.sourceBuffer
      if (!buffer) return reject(new Error('no media buffer'))
      const signal = this.controller.signal
      if (signal.aborted) return reject(new Error('the media buffer was replaced'))
      const cleanup = () => {
        buffer.removeEventListener('updateend', done)
        buffer.removeEventListener('error', failed)
        signal.removeEventListener('abort', aborted)
      }
      const done = () => {
        cleanup()
        resolve()
      }
      const failed = () => {
        cleanup()
        reject(new Error('the buffer refused to remove media'))
      }
      const aborted = () => {
        cleanup()
        reject(new Error('the media buffer was replaced'))
      }
      buffer.addEventListener('updateend', done)
      buffer.addEventListener('error', failed)
      signal.addEventListener('abort', aborted, { once: true })
      try {
        buffer.remove(from, to)
      } catch (error) {
        cleanup()
        reject(error)
      }
    })
  }

  private recover(why: string): boolean {
    if (this.closed || this.liveFile || !this.loadedWindow || performance.now() - this.recoveredAt < 60000) return false
    this.recoveredAt = performance.now()
    const generation = this.generation
    const at = this.positionMs()
    const playing = !this.video.paused
    this.log(`${why}; rebuilding once at ${Math.round(at)} ms`)
    void this.enqueue(async () => {
      if (generation === this.generation) await this.rebuild(at, () => playing)
    })
    return true
  }

  private onElementError = () => {
    if (!this.objectUrl || this.video.currentSrc !== this.objectUrl) return
    if (!this.recover('the preview element stopped on an error'))
      this.fail(this.generation, 'error', tr('The preview stopped on an error. Retry, or save the footage: it can still be saved.'))
  }

  private onFirstFrame = () => {
    const frame = this.firstFrame
    if (!frame || frame.generation !== this.generation || !this.objectUrl || this.video.currentSrc !== this.objectUrl || this.video.readyState < 2) return
    if (!this.video.videoWidth || !this.video.videoHeight) {
      // An accepted MIME type can still produce audio with no picture in WebView2.
      const wasLive = this.liveFile !== ''
      const wasPlaying = !this.video.paused
      const usingFallbackPicture = !wasLive && this.sdrPreview
      // The next poll opens Live again, on a copy.
      if (wasLive && this.beginLiveCopies(this.codecSent)) return
      const refused = this.codecSent
      this.generation += 1
      this.stopLive()
      this.release()
      if (!wasLive && !this.sdrPreview && this.options.fallback && !this.closed) {
        this.sdrPreview = true
        this.refusedCodec = refused
        this.log('audio-only picture; making viewing copies')
        this.noteFallback(true, true, 0)
        const target = this.askedMs
        const sessionId = this.session?.id
        const token = this.generation
        void this.enqueue(async () => {
          if (this.closed || this.generation !== token || this.session?.id !== sessionId) return
          await this.rebuild(target, () => wasPlaying)
        })
        return
      }
      // Leave the review window in place so polling does not keep retrying this decoder.
      this.loadedWindow ??= { startMs: this.askedMs, endMs: this.askedMs, firstChunk: 0, startsInGap: false }
      if (usingFallbackPicture) {
        this.noteFallback(false, false, 0)
        this.fail(
          this.generation,
          'error',
          tr('The preview copy played no picture in this preview. The original footage can still be saved.'),
        )
      } else {
        this.fail(this.generation, 'codec', tr('This codec cannot play in the preview. The footage can still be saved.'))
      }
      return
    }
    if (this.liveFile && !this.loadedChunks) return
    this.log(`first frame in ${Math.round(performance.now() - frame.startedAt)} ms`)
    this.firstFrame = undefined
    this.options.onState?.('ready')
  }

  private onSeeking = () => {
    clearTimeout(this.seekTimer)
    this.seekTimer = setTimeout(() => {
      const { video } = this
      if (this.closed || !this.sourceBuffer || !video.seeking) return
      const ranges = video.buffered
      for (let i = 0; i < ranges.length; i++) {
        if (video.currentTime < ranges.start(i) || video.currentTime >= ranges.end(i)) continue
        this.log(`seek stalled at ${video.currentTime.toFixed(2)} s; asking again`)
        this.seekRepeats += 1
        video.currentTime = video.currentTime
        return
      }
      this.onSeeking()
    }, SEEK_STALL_MS * 2 ** Math.min(this.seekRepeats, 4))
  }

  private onSeeked = () => {
    clearTimeout(this.seekTimer)
    this.seekRepeats = 0
    // `loadeddata` comes once. When it came before Live had enough to start, the jump to the edge had already dropped
    // the element below "has a picture", so the first frame is only seen here and the page waited for it for good.
    this.onFirstFrame()
    const stretch = this.loadedWindow
    if (!stretch) return
    const at = stretch.startMs + this.video.currentTime * 1000
    this.log(
      `seeked: asked ${Math.round(this.askedMs)} ms, at ${Math.round(at)} ms, readyState ${this.video.readyState}`,
    )
  }

  private release(): void {
    clearTimeout(this.seekTimer)
    this.seekRepeats = 0
    this.firstFrame = undefined
    this.controller.abort()
    this.sourceBuffer = undefined
    this.mediaSource = undefined
    this.initSent = undefined
    this.codecSent = ''
    if (this.objectUrl) URL.revokeObjectURL(this.objectUrl)
    this.objectUrl = undefined
    this.video.pause()
    this.video.removeAttribute('src')
    this.video.load()
    this.loadedChunks = 0
    this.lastEvictCheck = 0
    this.liveFile = ''
    this.liveJumpRequested = false
    this.readFrom('')
  }

  private enqueue(work: () => Promise<void>): Promise<void> {
    const next = this.queue.then(work, work)
    this.queue = next.catch(() => {})
    return next
  }

  /** One report per failure episode: true when this error is the one that ended a working append. */
  private appendFailure(error: unknown): boolean {
    const first = !this.appendFailed
    this.appendFailed = true
    this.appendError = String(error)
    if (!first) return false
    this.log(`append failed: ${this.appendError}`)
    this.options.onState?.(
      'append-failed',
      `This Timeline footage could not be added to the preview (${this.appendError}). The footage can still be saved.`,
    )
    return true
  }

  /** Data landed: whatever failed before is over, and the page stops being told about it. */
  private appendWorked(): void {
    if (!this.appendFailed) return
    this.appendFailed = false
    this.appendError = ''
    this.log('append works again')
  }

  private report(generation: number, error: unknown): void {
    if (generation !== this.generation) return
    // A 404 or a 410 is footage that was deleted under the player: the page can offer a retry or a move,
    // and it is not the same message as a stream the preview cannot read.
    const text = String(error)
    if (/\b(404|410)\b/.test(text)) {
      this.fail(generation, 'missing', tr('This part has been deleted. Pick another moment on the bar, or retry.'))
      return
    }
    this.fail(generation, 'error', trf('This Timeline footage could not be read by the preview ({text}). The footage can still be saved.', { text }))
  }

  private fail(generation: number, state: PlayerState, message: string): void {
    if (generation !== this.generation) return
    this.log(message)
    this.options.onState?.(state, message)
  }

  private log(message: string): void {
    this.options.onLog?.(message)
  }
}
