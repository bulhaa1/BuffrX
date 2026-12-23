/** The engine's `library_path_key`: the form a favorite is stored in (C `tolower`, so ASCII only). */
export function favoriteKey(file: string): string {
  let key = file.replaceAll('/', '\\').replace(/[A-Z]/g, (letter) => letter.toLowerCase())
  while (key.length > 3 && key.endsWith('\\')) key = key.slice(0, -1)
  return key
}

/** A file's name as the library shows it: an automatic "Replay 2026-12-21 23-08-12" reads as "Replay · 11:08 PM". */
export function shownName(name: string, mtime: number): string {
  const stem = name.replace(/\.[a-z0-9]{2,4}$/i, '')
  const automatic = /^(?:([A-Za-z]+) )?\d{4}-\d{2}-\d{2} \d{2}-\d{2}-\d{2}(?: \(\d+\))?$/.exec(stem)
  if (!automatic || !mtime) return stem
  const time = new Date(mtime * 1000).toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' })
  return automatic[1] ? `${automatic[1]} · ${time}` : time
}
