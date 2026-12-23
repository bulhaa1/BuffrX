// The editor's sequence as React holds it: the clips and music with their undo history (history.ts).

import { useCallback, useEffect, useMemo, useState, type SetStateAction } from 'react'
import { change, edited, EMPTY_HISTORY, forget, peek, redo, undo, type History, type Music } from './history.ts'
import type { SequenceClip } from './sequence.ts'

const resolve = <T,>(value: SetStateAction<T>, current: T): T => (typeof value === 'function' ? (value as (old: T) => T)(current) : value)

export function useSequence() {
  const [history, setHistory] = useState<History>(EMPTY_HISTORY)

  // A drag or a held key is one step of undo: the step ends when the pointer or the key comes up.
  useEffect(() => {
    const end = () => window.setTimeout(() => setHistory((h) => (h.key === null ? h : { ...h, key: null })), 0)
    window.addEventListener('pointerup', end)
    window.addEventListener('keyup', end)
    return () => {
      window.removeEventListener('pointerup', end)
      window.removeEventListener('keyup', end)
    }
  }, [])

  const commit = useCallback((next: SetStateAction<SequenceClip[]>, options?: { key?: string; added?: boolean }) => {
    setHistory((h) => change(h, (now) => ({ ...now, clips: resolve(next, now.clips) }), options))
  }, [])
  const select = useCallback((next: SetStateAction<SequenceClip[]>) => {
    setHistory((h) => peek(h, (now) => ({ ...now, clips: resolve(next, now.clips) })))
  }, [])
  const setMusic = useCallback((music: Music | null, key?: string) => {
    setHistory((h) => change(h, (now) => ({ ...now, music }), { key }))
  }, [])
  /** Starts over on these clips, with nothing to undo or discard (the file on disk was just rewritten). */
  const reset = useCallback((clips: SequenceClip[]) => {
    setHistory(() => ({ ...EMPTY_HISTORY, now: { clips, music: null } }))
  }, [])

  const actions = useMemo(() => ({
    commit,
    select,
    setMusic,
    reset,
    undo: () => setHistory(undo),
    redo: () => setHistory(redo),
    forget: () => setHistory(forget),
  }), [commit, select, setMusic, reset])

  return {
    ...actions,
    clips: history.now.clips,
    music: history.now.music,
    canUndo: history.past.length > 0,
    canRedo: history.future.length > 0,
    edited: edited(history),
  }
}

export type Sequence = ReturnType<typeof useSequence>
