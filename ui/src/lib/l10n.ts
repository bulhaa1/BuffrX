// The page's words in the person's language. The English text is the key, as in the engine (src/shared/l10n.h, locales/README.md):
// a text with no translation stays English. The shell puts the words there before any script runs, so a page has one
// language for as long as it is open, and a table made while the page loads may call tr() straight away.
//
//   tr('Save clip')
//   trf('Clip starts at {time}.', { time })            never a sentence built out of pieces
//   trn('{n} clip', '{n} clips', count)
//   trMessage(error)                                   English the engine or the shell made

type Values = Record<string, string | number>
interface Given {
  about: { id: string; rtl: boolean; decimal: string }
  words: Record<string, string | Record<string, string>>
  messages: string[]
}
const given = (globalThis as { __BUFFRX_LANGUAGE?: Given }).__BUFFRX_LANGUAGE

export const language = given?.about.id ?? 'en'
/** Right-to-left words. The layout stays as it is: time runs left to right in an editor. */
export const rtl = given?.about.rtl ?? false
/** For dates: the person's own system format in English, the chosen language otherwise. */
export const locale: string[] = given ? [language] : []

function own(key: string) {
  return given && Object.hasOwn(given.words, key) ? given.words[key] : undefined
}

export function tr(english: string): string {
  const found = own(english)
  return typeof found === 'string' && found ? found : english
}

function fill(text: string, values: Values): string {
  return text.replace(/\{(\w+)\}/g, (mark, name: string) => (Object.hasOwn(values, name) ? String(values[name]) : mark))
}

/** Between right-to-left words a number stays in front of its Latin unit: "2.89 GB", not "GB 2.89". */
export function keepUnits(text: string): string {
  return text.replace(/\d[\d.,]* ?[A-Za-z]+(?:\/s)?/g, '\u2066$&\u2069')
}

export function trf(english: string, values: Values): string {
  const text = fill(tr(english), values)
  return rtl ? keepUnits(text) : text
}

const plurals = given ? new Intl.PluralRules(language) : undefined
/** `other` is the key; English needs only the two forms given here. */
export function trn(one: string, other: string, n: number, values: Values = {}): string {
  const found = own(other)
  const text = found && typeof found === 'object' ? found[plurals!.select(n)] || found.other : undefined
  return fill(text || (n === 1 ? one : other), { n, ...values })
}

/** "1,5" where a comma parts the decimals. */
export function localNumber(text: string): string {
  return given && given.about.decimal !== '.' ? text.replace('.', given.about.decimal) : text
}

// The engine's own sentences with values in them, the longest first.
const templates = (given?.messages ?? []).filter((key) => own(key)).map((key) => {
  const parts = key.split(/\{(\w+)\}/)
  const names = parts.filter((_, i) => i % 2)
  const fixed = parts.filter((_, i) => i % 2 === 0)
  const pattern = new RegExp(`^${fixed.map((part) => part.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')).join('([^]+?)')}$`)
  return { key, names, pattern, weight: fixed.join('').length }
}).sort((a, b) => b.weight - a.weight)

function known(english: string, depth: number): string | undefined {
  const found = own(english)
  if (typeof found === 'string' && found) return found
  if (depth > 4) return undefined
  for (const { key, names, pattern } of templates) {
    const match = pattern.exec(english)
    if (match) return trf(key, Object.fromEntries(names.map((name, i) => [name, known(match[i + 1], depth + 1) ?? match[i + 1]])))
  }
  // Two texts put together: one sentence after another, or what failed and why. Each half stands on its own.
  for (const joint of ['\n\n', '. ', ': ', '; ', ', ']) {
    const keep = joint[0] === '.' ? 1 : 0
    for (let at = english.indexOf(joint); at >= 0; at = english.indexOf(joint, at + joint.length)) {
      const left = english.slice(0, at + keep)
      const right = english.slice(at + joint.length)
      const first = known(left, depth + 1)
      const second = right ? known(right, depth + 1) : undefined
      if (first !== undefined || second !== undefined) return (first ?? left) + joint.slice(keep) + (second ?? right)
    }
  }
  return undefined
}

/** A finished English text from the engine: known word for word, a known sentence with values in it, or two of those. */
export function trMessage(english: string): string {
  return given && english ? known(english, 0) ?? english : english
}

/** The texts written in a page's own HTML. tools/l10n.py reads the same ones. */
export function trPage(root: HTMLElement) {
  if (!given) return
  const texts = document.createTreeWalker(root, NodeFilter.SHOW_TEXT)
  while (texts.nextNode()) {
    const node = texts.currentNode as Text
    const english = node.data.trim()
    if (!english || node.parentElement!.closest('kbd, script, style')) continue
    const seconds = /^(\d+)s$/.exec(english)
    const words = seconds ? trf('{n}s', { n: seconds[1] }) : tr(english)
    if (words !== english) node.data = node.data.replace(english, () => words)
  }
  for (const element of root.querySelectorAll('[title], [aria-label]'))
    for (const name of ['title', 'aria-label']) {
      const english = element.getAttribute(name)
      if (english) element.setAttribute(name, tr(english))
    }
}

// The system's own face for a script JetBrains Mono does not have, Windows first, then Linux.
const SCRIPT_FONTS: Record<string, string> = {
  ja: '"Yu Gothic UI", Meiryo, "Noto Sans CJK JP", "Noto Sans JP", sans-serif',
  ko: '"Malgun Gothic", "Noto Sans CJK KR", "Noto Sans KR", sans-serif',
  'zh-CN': '"Microsoft YaHei UI", "Noto Sans CJK SC", "Noto Sans SC", sans-serif',
  'zh-TW': '"Microsoft JhengHei UI", "Noto Sans CJK TC", "Noto Sans TC", sans-serif',
  ar: '"Segoe UI", "Noto Sans Arabic", sans-serif',
  fa: '"Segoe UI", "Noto Sans Arabic", sans-serif',
  he: '"Segoe UI", "Noto Sans Hebrew", sans-serif',
}

if (given && typeof document !== 'undefined') {
  document.documentElement.lang = language
  if (SCRIPT_FONTS[language]) document.documentElement.style.setProperty('--script', SCRIPT_FONTS[language])
  if (rtl) document.documentElement.dataset.rtl = ''
}
