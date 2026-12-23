// Undo and redo for the whole sequence, in memory only: nothing is written anywhere, closing discards it.
// A step is a reference to the clips and music as they were; unchanged clips are shared, so a step costs little.

import type { SequenceClip } from './sequence.ts'

export interface Music {
  path: string
  volume: number
}

export interface Edit {
  clips: SequenceClip[]
  music: Music | null
}

export interface History {
  now: Edit
  /** `added` steps only brought files in: undoable, but nothing is lost by closing after them. */
  past: { edit: Edit; added: boolean }[]
  future: { edit: Edit; added: boolean }[]
  /** The gesture in hand: every change under one key is one step. */
  key: string | null
  /** An edit was made that can no longer be undone, so closing still has something to discard. */
  kept: boolean
}

export const EMPTY_HISTORY: History = { now: { clips: [], music: null }, past: [], future: [], key: null, kept: false }

const LIMIT = 100

export function change(history: History, next: (now: Edit) => Edit, options: { key?: string; added?: boolean } = {}): History {
  const now = next(history.now)
  if (now === history.now || (now.clips === history.now.clips && now.music === history.now.music)) return history
  if (options.key && history.key === options.key) return { ...history, now }
  return { ...history, now, past: [...history.past.slice(1 - LIMIT), { edit: history.now, added: !!options.added }], future: [], key: options.key ?? null }
}

/** A change that is not an edit (which part is selected): no step of its own. */
export function peek(history: History, next: (now: Edit) => Edit): History {
  const now = next(history.now)
  return now === history.now || (now.clips === history.now.clips && now.music === history.now.music) ? history : { ...history, now }
}

export function undo(history: History): History {
  const step = history.past[history.past.length - 1]
  if (!step) return history
  return { ...history, now: step.edit, past: history.past.slice(0, -1), future: [...history.future, { edit: history.now, added: step.added }], key: null }
}

export function redo(history: History): History {
  const step = history.future[history.future.length - 1]
  if (!step) return history
  return { ...history, now: step.edit, past: [...history.past, { edit: history.now, added: step.added }], future: history.future.slice(0, -1), key: null }
}

export const edited = (history: History) => history.kept || history.past.some((step) => !step.added)

/** Drops the steps but not the edit: used when an older state can no longer be brought back. */
export const forget = (history: History): History => ({ ...history, past: [], future: [], key: null, kept: edited(history) })
