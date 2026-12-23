// The Timeline preview's on-demand viewing copy client: one finalized chunk at a time, cached on disk by
// the shell helper (`timeline_preview_proxy`). The page supplies the Tauri transport, so the Timeline
// overlay and the editor's Timeline preview share cancellation, early-event and progress handling
// without importing the editor bundle into the timeline page.

import type { TimelineChunk } from '../lib/timeline/model.ts'

export interface TimelineProxyReply {
  output?: string
  id?: number
  cached?: boolean
}

export interface TimelineProxyDone {
  id?: number
  ok?: boolean
  output?: string
  error?: string
}

export interface TimelineSdrProxyTransport {
  invoke<T = unknown>(command: string, args?: Record<string, unknown>): Promise<T>
  listen(event: string, handler: (payload: unknown) => void): Promise<() => void>
}

export interface TimelineSdrProxy {
  /** Returns the cached fragmented copy of one finalized chunk, or rejects on cancel/failure. */
  prepare(chunk: TimelineChunk, signal: AbortSignal, onProgress?: (value: number) => void): Promise<string>
  close(): void
}

interface Pending {
  id: number
  output: string
  onProgress?: (value: number) => void
  resolve: (output: string) => void
  reject: (error: Error) => void
  cleanup: () => void
}

const MAX_EARLY = 16

function aborted(): Error {
  const error = new Error('the SDR preview copy was cancelled')
  error.name = 'AbortError'
  return error
}

export function createTimelineSdrProxy(transport: TimelineSdrProxyTransport): TimelineSdrProxy {
  const pending = new Map<number, Pending>()
  const active = new Set<() => void>()
  const earlyProgress = new Map<number, number>()
  const earlyDone = new Map<number, TimelineProxyDone>()
  const unlisteners: (() => void)[] = []
  let listeners: Promise<void> | undefined
  let starting = Promise.resolve()
  let stopped = false

  const remember = <T>(map: Map<number, T>, id: number, value: T) => {
    if (map.size >= MAX_EARLY && !map.has(id)) {
      const oldest = map.keys().next().value
      if (oldest !== undefined) map.delete(oldest)
    }
    map.set(id, value)
  }

  const cancel = (id: number) => {
    void transport.invoke('media_cancel', { id }).catch(() => undefined)
  }

  const finish = (entry: Pending, done: TimelineProxyDone) => {
    if (pending.get(entry.id) === entry) pending.delete(entry.id)
    entry.cleanup()
    if (done.ok) {
      const output = typeof done.output === 'string' && done.output ? done.output : entry.output
      if (output) entry.resolve(output)
      else entry.reject(new Error('the SDR preview copy finished without a file'))
    } else {
      entry.reject(new Error(done.error || 'the SDR preview copy failed'))
    }
  }

  const ensureListeners = async () => {
    if (!listeners) {
      listeners = (async () => {
        const offProgress = await transport.listen('media-progress', (payload) => {
          const update = payload as { id?: unknown; value?: unknown } | null
          if (_id(update) === undefined) return
          const id = update!.id as number
          const value = typeof update!.value === 'number' ? update!.value : 0
          const entry = pending.get(id)
          if (entry) entry.onProgress?.(Math.min(1, Math.max(0, value)))
          else remember(earlyProgress, id, value)
        })
        if (stopped) {
          offProgress()
          return
        }
        unlisteners.push(offProgress)
        const offDone = await transport.listen('media-done', (payload) => {
          const done = payload as TimelineProxyDone | null
          if (_id(done) === undefined) return
          const id = done!.id as number
          const entry = pending.get(id)
          if (entry) finish(entry, done!)
          else remember(earlyDone, id, done!)
        })
        if (stopped) {
          offDone()
          return
        }
        unlisteners.push(offDone)
      })()
    }
    await listeners
  }

  return {
    prepare(chunk, signal, onProgress) {
      if (stopped || signal.aborted) return Promise.reject(aborted())
      return new Promise<string>((resolve, reject) => {
        let id: number | undefined
        let finished = false
        let cleanup = () => {}
        const settleResolve = (output: string) => {
          if (finished) return
          finished = true
          cleanup()
          resolve(output)
        }
        const settleReject = (error: Error) => {
          if (finished) return
          finished = true
          cleanup()
          reject(error)
        }
        const onAbort = () => {
          const known = id
          if (known !== undefined) pending.delete(known)
          settleReject(aborted())
          if (known !== undefined) cancel(known)
        }
        cleanup = () => {
          signal.removeEventListener('abort', onAbort)
          active.delete(onAbort)
        }
        signal.addEventListener('abort', onAbort, { once: true })
        active.add(onAbort)

        // The start call can still be probing the file after a seek aborts. Wait for its reply and
        // cancel it before invoking the next start, so an older probe cannot replace a newer job.
        starting = starting.then(async () => {
          try {
            await ensureListeners()
            if (finished) return
            if (stopped) {
              settleReject(aborted())
              return
            }
            // One preview conversion at a time: a newer seek replaces any older request still in flight.
            for (const [oldId, old] of [...pending]) {
              pending.delete(oldId)
              old.cleanup()
              cancel(oldId)
              old.reject(new Error('superseded by a newer SDR preview request'))
            }
            const reply = await transport.invoke<TimelineProxyReply>('timeline_preview_proxy', {
              input: chunk.file,
              durationMs: chunk.endMs - chunk.startMs,
            })
            if (finished) {
              if (typeof reply?.id === 'number') cancel(reply.id)
              return
            }
            if (stopped) {
              if (typeof reply?.id === 'number') cancel(reply.id)
              settleReject(aborted())
              return
            }
            if (reply?.cached) {
              if (!reply.output) throw new Error('the SDR preview copy had no output')
              onProgress?.(1)
              settleResolve(reply.output)
              return
            }
            if (typeof reply?.id !== 'number') throw new Error('the SDR preview copy did not start')
            id = reply.id
            const entry: Pending = {
              id,
              output: reply.output ?? '',
              onProgress: (value) => {
                if (!finished) onProgress?.(Math.min(1, Math.max(0, value)))
              },
              resolve: settleResolve,
              reject: settleReject,
              cleanup,
            }
            pending.set(id, entry)
            // Events can arrive before the start call returns: consume an early outcome once.
            const progress = earlyProgress.get(id)
            if (progress !== undefined) {
              earlyProgress.delete(id)
              entry.onProgress?.(progress)
            }
            const done = earlyDone.get(id)
            if (done) {
              earlyDone.delete(id)
              finish(entry, done)
            }
          } catch (error) {
            settleReject(error instanceof Error ? error : new Error(String(error)))
          }
        })
      })
    },
    close() {
      if (stopped) return
      stopped = true
      // Every request, including one still waiting for its start reply, is rejected and cancelled.
      const cancellations = [...active]
      active.clear()
      for (const abort of cancellations) abort()
      for (const off of unlisteners.splice(0)) {
        try {
          off()
        } catch {
          /* a listener already gone is nothing to clean */
        }
      }
    },
  }
}

function _id(value: { id?: unknown } | null | undefined): unknown {
  return value && typeof value.id === 'number' ? value.id : undefined
}
