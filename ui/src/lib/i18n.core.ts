// The language without React. The Timeline preview is plain DOM on purpose ("no React, no editor bundle",
// ui/src/timeline/main.ts), so the strings are resolved here, where nothing pulls the framework in: i18n.ts
// adds the React hook and nothing else, and both pages read the same dictionary.
//
// English strings are the keys, exactly as in the engine's native interface. A string with no entry stays
// English, so a newly added upstream string is never blank.

import { zh } from './i18n.zh.ts'
import { zhTimeline } from './i18n.zh.timeline.ts'

export type Language = 'en' | 'zh-CN'

// The Timeline preview's own strings first, then the editor's: a string the two pages share is worded once,
// in i18n.zh.ts, and that wording wins here.
const dictionary = { ...zhTimeline, ...zh }

let current: Language = 'en'
const listeners = new Set<() => void>()

/** Resolves the stored setting ("auto" | "en" | "zh-CN") the way the engine does. */
export function resolveLanguage(setting: string | null | undefined): Language {
  if (setting === 'zh-CN' || setting === 'zh') return 'zh-CN'
  if (setting === 'en') return 'en'
  const tag = typeof navigator !== 'undefined' ? navigator.language : 'en'
  return tag.toLowerCase().startsWith('zh') ? 'zh-CN' : 'en'
}

/** Makes a stored setting current; true when the effective language changed. */
export function setLanguage(setting: string | null | undefined): boolean {
  const next = resolveLanguage(setting)
  if (next === current) return false
  current = next
  if (typeof document !== 'undefined') {
    document.documentElement.lang = next
    // The uppercase style is the interface's, not the language's: Chinese keeps its own case-less forms.
    document.documentElement.dataset.language = next
  }
  for (const notify of listeners) notify()
  return true
}

export function language(): Language {
  return current
}

/** A display string: English in, the current language out. */
export function t(english: string): string {
  return current === 'zh-CN' && Object.hasOwn(dictionary, english) ? dictionary[english] : english
}

/** A sentence with {0}, {1} placeholders; the translation may reorder them. */
export function tf(english: string, values: Record<string, string | number>): string {
  let out = t(english)
  for (const [key, value] of Object.entries(values)) out = out.replaceAll(`{${key}}`, () => String(value))
  return out
}

/** One of two English forms by count; both keys carry the same Chinese form. */
export function tn(singular: string, plural: string, count: number): string {
  return t(count === 1 ? singular : plural)
}

/** Registers a listener for language changes; returns the function that removes it. */
export function subscribe(notify: () => void): () => void {
  listeners.add(notify)
  return () => listeners.delete(notify)
}
