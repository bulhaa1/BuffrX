export interface DecodingInfoLike { supported?: boolean; smooth?: boolean; powerEfficient?: boolean }

export type DecodingInfoQuery = (config: {
  type: 'media-source'
  video: { contentType: string; width: number; height: number; bitrate: number; framerate: number }
}) => Promise<DecodingInfoLike>

export interface PlaybackHintOptions {
  width?: number
  height?: number
  bitrate?: number
  framerate?: number
  signal?: AbortSignal
  timeoutMs?: number
  mediaCapabilities?: { decodingInfo?: DecodingInfoQuery }
}

export function playbackCopyPreference(codec: string, hdr: boolean, info: DecodingInfoLike | null | undefined): boolean {
  if (!info) return false
  if (info.supported !== false && info.smooth !== false && info.powerEfficient !== false) return false
  const lower = codec.toLowerCase()
  const sourceHdr = hdr || /^(hvc1|hev1)\.2\b/.test(lower) || /^av01\..*\.10\b/.test(lower)
  if (sourceHdr) return !lower.startsWith('av01.')
  return !(lower.startsWith('avc1.') || lower.startsWith('avc3.'))
}

export async function preferPlaybackCopy(codec: string, hdr: boolean, options: PlaybackHintOptions = {}): Promise<boolean> {
  let media: { decodingInfo?: DecodingInfoQuery } | undefined = options.mediaCapabilities
  if (!media) {
    try {
      media = globalThis.navigator?.mediaCapabilities as unknown as { decodingInfo?: DecodingInfoQuery } | undefined
    } catch {
      media = undefined
    }
  }
  const decodingInfo = media?.decodingInfo
  if (typeof decodingInfo !== 'function') return false
  if (options.signal?.aborted) return false
  const positive = (value: number | undefined, fallback: number) => (typeof value === 'number' && value > 0 ? value : fallback)
  const config = {
    type: 'media-source' as const,
    video: {
      contentType: `video/mp4; codecs="${codec}"`,
      width: positive(options.width, 1920),
      height: positive(options.height, 1080),
      bitrate: options.bitrate ?? 12000000,
      framerate: options.framerate ?? 60,
    },
  }
  const timeoutMs = Math.max(1, options.timeoutMs ?? 400)
  return await new Promise<boolean>((resolve) => {
    let settled = false
    const finish = (value: boolean) => {
      if (settled) return
      settled = true
      clearTimeout(timer)
      options.signal?.removeEventListener('abort', onAbort)
      resolve(value)
    }
    const onAbort = () => finish(false)
    const timer = setTimeout(() => finish(false), timeoutMs)
    options.signal?.addEventListener('abort', onAbort, { once: true })
    if (options.signal?.aborted) {
      finish(false)
      return
    }
    Promise.resolve()
      .then(() => decodingInfo.call(media, config))
      .then((info) => finish(playbackCopyPreference(codec, hdr, info)), () => finish(false))
  })
}
