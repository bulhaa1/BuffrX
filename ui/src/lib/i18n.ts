// The editor's language: English strings are the keys, exactly as in the engine's native interface.
// A string with no entry stays English, so a newly added upstream string is never blank.
//
// The implementation lives in i18n.core.ts, which has no React in it: the Timeline preview is plain DOM and
// must not load the framework, so both pages read the same dictionary through the same functions. This file
// adds only the React hook.

import { useSyncExternalStore } from 'react'
import { language, subscribe } from './i18n.core.ts'
import type { Language } from './i18n.core.ts'

export type { Language } from './i18n.core.ts'
export { resolveLanguage, setLanguage, language, t, tf, tn } from './i18n.core.ts'

/** Subscribes a component to language changes; the value itself is only read through t(). */
export function useLanguage(): Language {
  return useSyncExternalStore(subscribe, language)
}
