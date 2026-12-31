import { tr } from './l10n.ts'
// A clip's picture settings and the maths behind them. The colour is worked out once, here, into a 3D table:
// the preview samples it in WebGL and the export hands the same table to FFmpeg's lut3d, so both show one picture.

export interface Look {
  /** Colour, -100..100; 0 leaves the file as it is. */
  exp: number
  con: number
  hi: number
  sh: number
  temp: number
  tint: number
  vib: number
  sat: number
  /** Effects, 0..100. */
  blur: number
  sharp: number
  vig: number
}

export const PLAIN: Look = { exp: 0, con: 0, hi: 0, sh: 0, temp: 0, tint: 0, vib: 0, sat: 0, blur: 0, sharp: 0, vig: 0 }

export const LIGHT_KEYS = [['exp', tr('Exposure')], ['con', tr('Contrast')], ['hi', tr('Highlights')], ['sh', tr('Shadows')]] as const
export const COLOR_KEYS = [['temp', tr('Warmth')], ['tint', tr('Tint')], ['vib', tr('Vibrance')], ['sat', tr('Saturation')]] as const
export const EFFECT_KEYS = [['blur', tr('Smooth motion')], ['sharp', tr('Sharpen')], ['vig', tr('Vignette')]] as const

const KEYS = Object.keys(PLAIN) as (keyof Look)[]
export const isPlain = (look: Look) => KEYS.every((key) => look[key] === PLAIN[key])
export const hasColor = (look: Look) => !!(look.exp || look.con || look.hi || look.sh || look.temp || look.tint || look.vib || look.sat)

const clamp01 = (v: number) => Math.min(1, Math.max(0, v))
const luma = (r: number, g: number, b: number) => 0.2126 * r + 0.7152 * g + 0.0722 * b

/** One colour through the look; channels are 0..1. */
export function colorOf(look: Look, r: number, g: number, b: number): [number, number, number] {
  const gain = 2 ** (look.exp / 100)
  r *= gain * (1 + (look.temp / 100) * 0.15)
  g *= gain * (1 - (look.tint / 100) * 0.1)
  b *= gain * (1 - (look.temp / 100) * 0.15)
  const contrast = 1 + (look.con / 100) * 0.5
  r = clamp01((r - 0.5) * contrast + 0.5)
  g = clamp01((g - 0.5) * contrast + 0.5)
  b = clamp01((b - 0.5) * contrast + 0.5)
  // Shadows and highlights bend the middle of their own end; black and white stay where they are.
  const l = luma(r, g, b)
  const lift = (look.sh / 100) * 1.2 * l * (1 - l) ** 2 + (look.hi / 100) * 1.2 * l ** 2 * (1 - l)
  r = clamp01(r + lift)
  g = clamp01(g + lift)
  b = clamp01(b + lift)
  // Vibrance moves the dull colours more than the vivid ones.
  const spread = Math.max(r, g, b) - Math.min(r, g, b)
  const chroma = (1 + look.sat / 100) * (1 + (look.vib / 100) * (1 - spread))
  const grey = luma(r, g, b)
  return [clamp01(grey + (r - grey) * chroma), clamp01(grey + (g - grey) * chroma), clamp01(grey + (b - grey) * chroma)]
}

export const LUT_SIZE = 33

/** The table as RGB bytes, red changing fastest: the order of a .cube file and of a WebGL 3D texture. */
export function buildLut(look: Look, size = LUT_SIZE): Uint8Array {
  const table = new Uint8Array(size * size * size * 3)
  let at = 0
  for (let b = 0; b < size; b++) {
    for (let g = 0; g < size; g++) {
      for (let r = 0; r < size; r++) {
        const out = colorOf(look, r / (size - 1), g / (size - 1), b / (size - 1))
        table[at++] = Math.round(out[0] * 255)
        table[at++] = Math.round(out[1] * 255)
        table[at++] = Math.round(out[2] * 255)
      }
    }
  }
  return table
}

export function base64Url(bytes: Uint8Array): string {
  let text = ''
  for (let i = 0; i < bytes.length; i += 0x8000) text += String.fromCharCode(...bytes.subarray(i, i + 0x8000))
  return btoa(text).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '')
}

export const sharpenAmount = (sharp: number) => (sharp / 100) * 1.5
/** FFmpeg's vignette angle: the picture is multiplied by cos(angle * distance / corner distance)^4. */
export const vignetteAngle = (vig: number) => ((vig / 100) * Math.PI) / 3