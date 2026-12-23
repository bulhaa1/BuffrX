// Reading one Timeline chunk over the `media` scheme. The scheme hands a large file out in 8 MiB
// pieces; asking by `?piece=<offset>` keeps the request simple for CORS, where a Range header would
// trigger an OPTIONS preflight the scheme does not answer. This keeps asking until the file's own
// total is in hand.

/** Pieces asked for together: as many as the scheme has workers (src-tauri pool.rs). Most of a piece's time is the hand-over
 *  to the page, so a busy game's chunk arrives several times sooner than piece by piece. */
const AT_ONCE = 4

const CONTENT_RANGE = /^bytes (\d+)-(\d+)\/(\d+)$/
// Bound early allocation so an unexpectedly large file still grows with the bytes received.
const MAX_PREALLOCATED_BYTES = 64 * 1024 * 1024

const join = (pieces: Uint8Array[], total: number): Uint8Array => {
  if (pieces.length === 1) return pieces[0]
  const whole = new Uint8Array(total)
  let at = 0
  for (const piece of pieces) {
    whole.set(piece, at)
    at += piece.length
  }
  return whole
}

/**
 * The file at `url`, starting at `from`: a 200 is taken as it stands, a 206 says how large a piece
 * and the file are, and the rest is asked for a few pieces at a time. `from` is what a live chunk asks for, so a tick pays only for the bytes flushed since the
 * last one instead of the whole file again.
 */
export const fetchChunkBytes = async (
  url: string,
  signal?: AbortSignal,
  fetchImpl: typeof fetch = fetch,
  from = 0,
  fileState: 'growing' | 'finalized' = 'growing',
): Promise<Uint8Array> => {
  const pieces: Uint8Array[] = []
  let assembled: Uint8Array | undefined
  let pieceSize = 0
  let received = from
  let ask = 1
  for (;;) {
    const replies = await Promise.all(Array.from({ length: ask }, async (_, i) => {
      const reply = await fetchImpl(`${url}${url.includes('?') ? '&' : '?'}piece=${received + i * pieceSize}`, { signal })
      return { reply, bytes: reply.status === 200 || reply.status === 206 ? new Uint8Array(await reply.arrayBuffer()) : undefined }
    }))
    let total = 0
    for (const { reply, bytes } of replies) {
      if (!bytes) throw new Error(`${url} answered ${reply.status}`)
      if (reply.status === 200) return bytes.subarray(from)
      const range = CONTENT_RANGE.exec(reply.headers.get('Content-Range')?.trim() ?? '')
      if (!range) throw new Error(`${url} answered 206 without a usable Content-Range`)
      const start = Number(range[1])
      total = Number(range[3])
      if (start !== received) {
        throw new Error(`${url} answered from ${start} while ${received} bytes were read`)
      }
      if (bytes.length === 0) throw new Error(`${url} stopped at ${received} of ${total} bytes`)
      if (received === from) {
        pieceSize = bytes.length
        if (received + bytes.length >= total) return bytes
        if (fileState === 'finalized' && total - from <= MAX_PREALLOCATED_BYTES) {
          assembled = new Uint8Array(total - from)
        }
      }
      // A finalized file can still be replaced during a read. Preserve the prefix
      // and resume collecting pieces if the reported size changes.
      if (assembled && (total - from !== assembled.length || received + bytes.length > total)) {
        pieces.push(assembled.subarray(0, received - from))
        assembled = undefined
      }
      if (assembled) assembled.set(bytes, received - from)
      else pieces.push(bytes)
      received += bytes.length
    }
    if (received >= total) return assembled ?? join(pieces, received - from)
    ask = Math.min(AT_ONCE, Math.ceil((total - received) / pieceSize))
  }
}

export const fetchFinalizedChunkBytes = async (url: string, signal: AbortSignal): Promise<Uint8Array> => {
  try {
    return await fetchChunkBytes(url, signal, fetch, 0, 'finalized')
  } catch (error) {
    if (signal.aborted) throw error
    // One more try: a disk that was busy or a file another program held for a moment must not end playback.
    await new Promise((resolve) => setTimeout(resolve, RETRY_MS))
    signal.throwIfAborted()
    return fetchChunkBytes(url, signal, fetch, 0, 'finalized')
  }
}
const RETRY_MS = 400
