/** True when the user agent names Linux (WebKitGTK on Linux). */
export function platformIsLinux(userAgent: string | undefined): boolean {
  return typeof userAgent === 'string' && /Linux/.test(userAgent)
}

/** True when this page runs on the Linux build. */
export function isLinux(): boolean {
  return typeof navigator !== 'undefined' && platformIsLinux(navigator.userAgent)
}

/**
 * The key two paths are compared by: case-insensitive with backslashes on Windows, case-sensitive
 * with forward slashes on Linux. A trailing separator is ignored except at a root.
 * `ascii` keeps the Windows key compatible with the engine's C `tolower`; JavaScript's default folds more.
 */
export function pathKey(path: string, linux = isLinux(), ascii = false): string {
  if (linux) {
    let key = path
    while (key.length > 1 && key.endsWith('/')) key = key.slice(0, -1)
    return key
  }
  let key = path.replaceAll('/', '\\')
  while (key.length > 3 && key.endsWith('\\')) key = key.slice(0, -1)
  return ascii ? key.replace(/[A-Z]/g, (letter) => letter.toLowerCase()) : key.toLowerCase()
}

/** A sentence about deleted files, in the words of the desktop: the folder is the Trash on Linux and the Recycle Bin on Windows. */
export function trashText(trash: string, recycleBin: string): string {
  return isLinux() ? trash : recycleBin
}
