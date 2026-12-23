// snake_case <-> camelCase, the one translation between the engine and the interface (AGENTS.md:
// convert once, in the bridge layer). Pure, so it is tested on its own.

export type Json = Record<string, unknown>

const camel = (key: string) => key.replace(/_([a-z0-9])/g, (_, c: string) => c.toUpperCase())
const snake = (key: string) => key.replace(/[A-Z]/g, (c) => `_${c.toLowerCase()}`)
// Values that are maps keyed by someone else's names (libobs settings, executables) are carried
// through untouched.
const OPAQUE = new Set(['encoder_options', 'encoderOptions', 'problems', 'patch'])

function convert(value: unknown, rename: (key: string) => string): unknown {
  if (Array.isArray(value)) return value.map((item) => convert(item, rename))
  if (value && typeof value === 'object') {
    const out: Json = {}
    for (const [key, inner] of Object.entries(value as Json)) {
      out[rename(key)] = OPAQUE.has(key) ? inner : convert(inner, rename)
    }
    return out
  }
  return value
}

export const fromEngine = <T>(value: unknown) => convert(value, camel) as T
export const toEngine = (value: unknown) => convert(value, snake) as Json

/** Color wire tokens from src/engine/media_color.h; anything else is untrusted. */
export type VideoColorClass = 'sdr' | 'pq' | 'hlg' | 'ambiguous'
export type ColorPrimaries =
  | 'unknown'
  | 'bt709'
  | 'bt2020'
  | 'smpte170m'
  | 'bt470bg'
  | 'bt470m'
  | 'smpte240m'
  | 'film'
  | 'smpte428'
  | 'smpte431'
  | 'smpte432'
  | 'ebu3213'
export type ColorTransfer =
  | 'unknown'
  | 'bt709'
  | 'smpte170m'
  | 'smpte240m'
  | 'bt470m'
  | 'bt470bg'
  | 'linear'
  | 'log100'
  | 'log316'
  | 'iec61966-2-4'
  | 'bt1361e'
  | 'iec61966-2-1'
  | 'bt2020-10'
  | 'bt2020-12'
  | 'smpte2084'
  | 'arib-std-b67'
  | 'smpte428'
  | 'vlog'
export type ColorMatrix =
  | 'unknown'
  | 'gbr'
  | 'bt709'
  | 'smpte170m'
  | 'bt470bg'
  | 'fcc'
  | 'smpte240m'
  | 'ycgco'
  | 'bt2020nc'
  | 'bt2020c'
  | 'smpte2085'
  | 'chroma-derived-nc'
  | 'chroma-derived-c'
  | 'ictcp'
  | 'ipt-c2'
  | 'ycgco-re'
  | 'ycgco-ro'
export type ColorRange = 'unknown' | 'limited' | 'full'

export interface VideoColor {
  bitDepth: number
  primaries: ColorPrimaries
  transfer: ColorTransfer
  matrix: ColorMatrix
  range: ColorRange
  classification: VideoColorClass
  conflict: boolean
}

const PRIMARIES: ReadonlySet<ColorPrimaries> = new Set<ColorPrimaries>([
  'unknown', 'bt709', 'bt2020', 'smpte170m', 'bt470bg', 'bt470m',
  'smpte240m', 'film', 'smpte428', 'smpte431', 'smpte432', 'ebu3213',
])
const TRANSFERS: ReadonlySet<ColorTransfer> = new Set<ColorTransfer>([
  'unknown', 'bt709', 'smpte170m', 'smpte240m', 'bt470m', 'bt470bg', 'linear',
  'log100', 'log316', 'iec61966-2-4', 'bt1361e', 'iec61966-2-1', 'bt2020-10',
  'bt2020-12', 'smpte2084', 'arib-std-b67', 'smpte428', 'vlog',
])
const MATRICES: ReadonlySet<ColorMatrix> = new Set<ColorMatrix>([
  'unknown', 'gbr', 'bt709', 'smpte170m', 'bt470bg', 'fcc', 'smpte240m',
  'ycgco', 'bt2020nc', 'bt2020c', 'smpte2085', 'chroma-derived-nc',
  'chroma-derived-c', 'ictcp', 'ipt-c2', 'ycgco-re', 'ycgco-ro',
])
const RANGES: ReadonlySet<ColorRange> = new Set<ColorRange>(['unknown', 'limited', 'full'])
const CLASSIFICATIONS: ReadonlySet<VideoColorClass> = new Set<VideoColorClass>(['sdr', 'pq', 'hlg', 'ambiguous'])
const SDR_TRANSFERS: ReadonlySet<ColorTransfer> = new Set<ColorTransfer>([
  'bt709', 'smpte170m', 'smpte240m', 'bt470m', 'bt470bg', 'iec61966-2-4',
  'bt1361e', 'iec61966-2-1', 'bt2020-10', 'bt2020-12',
])

export const unknownVideoColor = (): VideoColor => ({
  bitDepth: 0,
  primaries: 'unknown',
  transfer: 'unknown',
  matrix: 'unknown',
  range: 'unknown',
  classification: 'ambiguous',
  conflict: false,
})

function colorToken<T extends string>(raw: unknown, allowed: ReadonlySet<T>): T | null {
  return typeof raw === 'string' && allowed.has(raw as T) ? (raw as T) : null
}

function derivedColorClass(transfer: ColorTransfer, conflict: boolean): VideoColorClass {
  if (conflict) return 'ambiguous'
  if (transfer === 'smpte2084') return 'pq'
  if (transfer === 'arib-std-b67') return 'hlg'
  if (SDR_TRANSFERS.has(transfer)) return 'sdr'
  return 'ambiguous'
}

/** Converts `--media-info`'s `video_color`; missing, malformed or conflicting data stays ambiguous. */
export function videoColorFromEngine(value: unknown): VideoColor {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return unknownVideoColor()
  const raw = value as Json
  const bitDepth =
    typeof raw.bit_depth === 'number' && Number.isInteger(raw.bit_depth) && raw.bit_depth >= 0
      ? raw.bit_depth
      : null
  const primaries = colorToken<ColorPrimaries>(raw.primaries, PRIMARIES)
  const transfer = colorToken<ColorTransfer>(raw.transfer, TRANSFERS)
  const matrix = colorToken<ColorMatrix>(raw.matrix, MATRICES)
  const range = colorToken<ColorRange>(raw.range, RANGES)
  const parsedClassification = colorToken<VideoColorClass>(raw.classification, CLASSIFICATIONS)
  const parsedConflict = typeof raw.conflict === 'boolean' ? raw.conflict : null
  const malformed = bitDepth === null || !primaries || !transfer || !matrix || !range ||
    !parsedClassification || parsedConflict === null
  const safeTransfer = transfer ?? 'unknown'
  const derived = derivedColorClass(safeTransfer, parsedConflict === true)
  const untrusted = malformed || parsedClassification !== derived
  return {
    bitDepth: bitDepth ?? 0,
    primaries: primaries ?? 'unknown',
    transfer: safeTransfer,
    matrix: matrix ?? 'unknown',
    range: range ?? 'unknown',
    classification: untrusted ? 'ambiguous' : parsedClassification,
    conflict: parsedConflict === true || untrusted,
  }
}
