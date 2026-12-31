import { kindName } from '../lib/clip_label.ts'
import { locale } from '../lib/l10n.ts'
import { isLinux, pathKey } from '../lib/platform.ts'

/** The engine's `library_path_key`: case-insensitive ASCII on Windows, case-sensitive on Linux. */
export function favoriteKey(file: string, linux = isLinux()): string {
  return pathKey(file, linux, !linux)
}

/** Matches both current Linux case-sensitive keys and pre-upgrade lowercased-backslash keys from ui.json. */
export function favoriteHas(favorites: ReadonlySet<string>, file: string, linux = isLinux()): boolean {
  if (!file) return false
  if (favorites.has(favoriteKey(file, linux))) return true
  return linux && favorites.has(pathKey(file, false, true))
}

/** A file's name as the library shows it: an automatic "Replay 2026-12-21 23-08-12" reads as "Replay · 11:08 PM". */
export function shownName(name: string, mtime: number): string {
  const stem = name.replace(/\.[a-z0-9]{2,4}$/i, '')
  const automatic = /^(?:([A-Za-z]+) )?\d{4}-\d{2}-\d{2} \d{2}-\d{2}-\d{2}(?: \(\d+\))?$/.exec(stem)
  if (!automatic || !mtime) return stem
  const time = new Date(mtime * 1000).toLocaleTimeString(locale, { hour: 'numeric', minute: '2-digit' })
  return automatic[1] ? `${kindName(automatic[1])} · ${time}` : time
}
