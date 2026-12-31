// Which dynamic range an export offers. Pure, so the rules are tested on their own.
import { tr } from './l10n.ts'

export type HdrExportChoice = 'keep' | 'sdr'

export interface HdrExportPlan {
  show: boolean
  keepAllowed: boolean
  note: string
}

/** HDR covers both PQ (HDR10) and HLG wire tokens; anything else stays SDR. */
export const isHdrClassification = (classification: string) =>
  classification === 'hdr' || classification === 'pq' || classification === 'hlg'

export function hdrExportPlan(clips: { classification: string; graded: boolean }[]): HdrExportPlan {
  if (!clips.some((clip) => isHdrClassification(clip.classification))) return { show: false, keepAllowed: false, note: '' }
  if (clips.some((clip) => !isHdrClassification(clip.classification))) {
    return { show: true, keepAllowed: false, note: tr('Exports in SDR: HDR and SDR clips are joined in SDR.') }
  }
  if (clips.some((clip) => clip.classification === 'pq') && clips.some((clip) => clip.classification === 'hlg')) {
    return { show: true, keepAllowed: false, note: tr('Exports in SDR: PQ and HLG clips are joined in SDR.') }
  }
  if (clips.some((clip) => clip.graded)) {
    return { show: true, keepAllowed: false, note: tr('Exports in SDR: colour grading works in SDR.') }
  }
  return { show: true, keepAllowed: true, note: '' }
}

export function jobDynamicRange(plan: HdrExportPlan, choice: HdrExportChoice): HdrExportChoice | undefined {
  if (!plan.show) return undefined
  if (!plan.keepAllowed) return 'sdr'
  return choice
}
