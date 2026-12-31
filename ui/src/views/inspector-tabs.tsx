// What each tab of the editor's inspector holds. Edit, Color and Effects change the clips; Export sets how
// the sequence is saved and shows the save's progress. Sound is in the mixer pane (Mixer.tsx).

import clsx from 'clsx'
import { Button, Segmented, Select, Slider } from '../components/ui'
import { Icon, type IconName } from '../components/icons'
import { duration, fileName } from '../lib/format'
import type { HdrExportChoice, HdrExportPlan } from '../lib/hdr-export'
import { clipOutputLength, clipVideoColor, type Crop, type SequenceClip } from '../lib/sequence'
import { COLOR_KEYS, EFFECT_KEYS, hasColor, LIGHT_KEYS, type Look } from '../lib/look'
import { keptLength } from '../lib/segments'
import { sizeText, type MakeFor } from '../lib/export_size'
import { ASPECTS, QUALITY, SPEEDS } from './editor-parts'
import { localNumber, tr, trf, trn } from '../lib/l10n.ts'

/** A change to the picture: colour and effects (on one clip or all), or the crop every clip shares. */
export interface LookPatch {
  look?: Partial<Look>
  aspect?: string
  ratio?: number | null
  crop?: Crop
}

/** Shown in every tab while there is no clip to change. */
export function NothingToEdit() {
  return <p className="p-4 text-[13px] leading-relaxed text-faint">{tr('Add a clip to edit it.')}</p>
}

export function Section({ title, aside, children }: { title: string; aside?: React.ReactNode; children: React.ReactNode }) {
  return (
    <div className="inspector-section">
      <div className="mb-2.5 flex min-h-6 items-center justify-between gap-2">
        <span className="section-title">{title}</span>
        {aside}
      </div>
      {children}
    </div>
  )
}

/** Choices as large cells, each with a picture of what it does. */
export function Tiles<T extends string>({ label, value, onChange, options }: {
  label: string
  value: T
  onChange: (value: T) => void
  options: { value: T; label: string; art: React.ReactNode; hint?: string }[]
}) {
  return (
    <div role="radiogroup" aria-label={label} className="grid grid-cols-3 gap-1.5">
      {options.map((option) => (
        <button type="button" key={option.value} role="radio" aria-checked={option.value === value} className="editor-tile" onClick={() => onChange(option.value)}>
          <span className="grid h-7 place-items-center">{option.art}</span>
          <b>{option.label}</b>
          {option.hint && <span>{option.hint}</span>}
        </button>
      ))}
    </div>
  )
}

/** A crop shape drawn as the rectangle it keeps. */
export function Shape({ ratio, dashed }: { ratio: number; dashed?: boolean }) {
  const width = Math.round(Math.min(34, 26 * ratio))
  const height = Math.round(width / ratio)
  return <span aria-hidden className={clsx('block border-2 border-current', dashed && 'border-dashed')} style={{ width, height }} />
}

export function EditTab({ clip, look, update }: {
  clip: SequenceClip
  look: (patch: LookPatch) => void
  update: (patch: Partial<SequenceClip>) => void
}) {
  const cropOn = clip.aspect !== 'off'
  const cropping = clip.crop.width > 0 && (clip.crop.width < clip.width || clip.crop.height < clip.height)
  const retimed = clip.speed !== 1
  return (
    <div className="editor-sections">
      <Section title={tr('Crop · all clips')} aside={<span className="num text-[12px] text-muted">{cropping ? `${clip.crop.width}×${clip.crop.height}` : `${clip.width}×${clip.height}`}</span>}>
        <Tiles
          label={tr('Crop shape')}
          value={clip.aspect}
          onChange={(value) => look({ aspect: value, ratio: ASPECTS.find((a) => a.value === value)?.ratio ?? null })}
          options={ASPECTS.map((a) => ({ value: a.value, label: a.label, art: <Shape ratio={a.ratio ?? (clip.width / clip.height || 16 / 9)} dashed={a.ratio === null} /> }))}
        />
        {cropOn && <div className="mt-2 text-[12px] text-muted">{tr('Drag the frame on the picture.')}</div>}
      </Section>
      <Section title={tr('Speed')} aside={<span className="num text-[12px] text-muted">{duration(keptLength(clip.parts))}{retimed && <b className="text-accent"> → {duration(clipOutputLength(clip))}</b>}</span>}>
        <Segmented label={tr('Speed')} className="editor-chips" value={String(clip.speed)} onChange={(value) => update({ speed: Number(value) })} options={SPEEDS.map((value) => ({ value: String(value), label: `${localNumber(String(value))}×` }))} />
      </Section>
    </div>
  )
}

/** Which clips a slider changes. */
export type Scope = 'one' | 'all'

function ScopeChoice({ scope, onScope }: { scope: Scope; onScope: (scope: Scope) => void }) {
  return (
    <div className="inspector-section !pb-0">
      <Segmented label={tr('Apply to')} className="editor-chips" value={scope} onChange={onScope} options={[{ value: 'all', label: tr('All clips') }, { value: 'one', label: tr('This clip') }]} />
    </div>
  )
}

/** The colours a slider moves between, where it has a direction worth seeing. */
const TRACKS: Partial<Record<keyof Look, string>> = {
  exp: 'linear-gradient(90deg, #111, #eee)',
  temp: 'linear-gradient(90deg, #3d7bff, #777, #ff9a3d)',
  tint: 'linear-gradient(90deg, #3ecf6a, #777, #e25bd0)',
  vib: 'linear-gradient(90deg, #777, #ff5d5d, #ffd23d, #4ad6a0)',
  sat: 'linear-gradient(90deg, #777, #ff4d5e)',
}

function LookSliders({ keys, clip, min, look }: { keys: readonly (readonly [keyof Look, string])[]; clip: SequenceClip; min: number; look: (patch: LookPatch) => void }) {
  return (
    <div className="flex flex-col gap-2.5">
      {keys.map(([key, name]) => (
        <div key={key} onDoubleClick={() => look({ look: { [key]: 0 } })}>
          <div className="flex items-baseline justify-between">
            <span className={clsx('text-[12px] font-bold', clip.look[key] ? 'text-ink' : 'text-muted')}>{name}</span>
            <span className={clsx('num text-[12px] font-bold', clip.look[key] ? 'text-accent' : 'text-faint')}>{min < 0 && clip.look[key] > 0 ? `+${clip.look[key]}` : clip.look[key]}</span>
          </div>
          <Slider
            label={name}
            value={clip.look[key]}
            min={min}
            max={100}
            step={5}
            centred={min < 0}
            track={TRACKS[key]}
            onChange={(value) => look({ look: { [key]: value } })}
            onCommit={(value) => look({ look: { [key]: value } })}
          />
        </div>
      ))}
    </div>
  )
}

interface LookTab {
  clip: SequenceClip
  look: (patch: LookPatch) => void
  scope: Scope
  onScope: (scope: Scope) => void
}

const HDR_NOTE = <p className="mt-3 text-[12px] leading-relaxed text-muted">{tr('An HDR clip with a look saves in SDR.')}</p>
const isHdr = (clip: SequenceClip) => ['hdr', 'pq', 'hlg'].includes(clipVideoColor(clip).classification)

export function ColorTab({ clip, look, scope, onScope }: LookTab) {
  const reset = [...LIGHT_KEYS, ...COLOR_KEYS].map(([key]) => [key, 0])
  return (
    <div className="editor-sections">
      <ScopeChoice scope={scope} onScope={onScope} />
      <Section title={tr('Light')}>
        <LookSliders keys={LIGHT_KEYS} clip={clip} min={-100} look={look} />
      </Section>
      <Section title={tr('Color')} aside={<Button variant="ghost" icon="refresh" className="h-6" isDisabled={!hasColor(clip.look)} onPress={() => look({ look: Object.fromEntries(reset) })}>{tr('Reset')}</Button>}>
        <LookSliders keys={COLOR_KEYS} clip={clip} min={-100} look={look} />
        {isHdr(clip) && HDR_NOTE}
      </Section>
    </div>
  )
}

export function EffectsTab({ clip, look, scope, onScope }: LookTab) {
  const set = EFFECT_KEYS.some(([key]) => clip.look[key] > 0)
  return (
    <div className="editor-sections">
      <ScopeChoice scope={scope} onScope={onScope} />
      <Section title={tr('Effects')} aside={<Button variant="ghost" icon="refresh" className="h-6" isDisabled={!set} onPress={() => look({ look: Object.fromEntries(EFFECT_KEYS.map(([key]) => [key, 0])) })}>{tr('Reset')}</Button>}>
        <LookSliders keys={EFFECT_KEYS} clip={clip} min={0} look={look} />
      </Section>
    </div>
  )
}

export type { MakeFor }

export interface ExportPanel {
  clips: number
  canReplace: boolean
  /** The name the saved copy is given, as typed in this tab. */
  name: string
  onName: (value: string) => void
  /** Why the typed name cannot be saved; empty when it can. */
  nameError: string
  /** Where the file is headed; it sets the shape and the size. */
  makeFor: MakeFor
  onMakeFor: (value: MakeFor) => void
  quality: number
  onQuality: (value: number) => void
  resolution: string
  onResolution: (value: string) => void
  hdr: HdrExportPlan
  hdrChoice: HdrExportChoice
  onHdrChoice: (value: HdrExportChoice) => void
  /** The picture that sets the output shape, for the size choices. */
  frameHeight: number
  frameWidth: number
  exportable: boolean
  /** About how many bytes the save will come to; 0 when it cannot be said. */
  estimate: number
  busy: boolean
  clipsDir: string
  /** Why the sequence cannot be joined, when it cannot. */
  warning: string | null
  replacing: boolean
  progress: { id: number; value: number }[]
  onCancel: (id: number) => void
  onReplace: () => void
  onSave: (share: boolean) => void
  done: string | null
  doneStale: boolean
  doneShareable: boolean
  shareable: boolean
  onShare: () => void
  onShow: () => void
  onCopy: () => void
}

export function ExportTab(p: ExportPanel) {
  return (
    <div className="editor-sections flex min-h-0 flex-1 flex-col">
      <div inert={p.replacing} className="min-h-0 flex-1 overflow-y-auto">
        <Section title={tr('Make it for')}>
          <Tiles
            label={tr('Make it for')}
            value={p.makeFor}
            onChange={p.onMakeFor}
            options={([['original', tr('Original'), 'film', tr('As edited')], ['discord', 'Discord', 'share', tr('Under 20 MB')], ['shorts', 'Shorts', 'crop', tr('9:16 tall')]] as [MakeFor, string, IconName, string][])
              .map(([value, label, icon, hint]) => ({ value, label, hint, art: <Icon name={icon} size={20} /> }))}
          />
        </Section>
        {p.makeFor !== 'discord' && (
          <Section title={tr('Quality')}>
            <Select label={tr('Quality')} value={p.quality} onChange={p.onQuality} options={QUALITY.map((q) => ({ value: q.value, label: q.label, hint: q.hint }))} className="w-full" />
          </Section>
        )}
        {p.makeFor === 'original' && <Section title={tr('Size')}>
          <Select
            label={tr('Output size')}
            value={p.resolution}
            onChange={(value) => p.onResolution(String(value))}
            options={[
              { value: 'original', label: trf('Original ({frameWidth}×{frameHeight})', { frameWidth: p.frameWidth, frameHeight: p.frameHeight }) },
              ...[1440, 1080, 720].filter((h) => h < p.frameHeight).map((h) => ({ value: String(h), label: `${h}p` })),
            ]}
            className="w-full"
          />
          {p.clips > 1 && (
            <p
              className="mt-2 text-[12px] leading-snug text-muted"
              title={tr('Every clip is re-encoded to the first one\'s shape, with its own crop, colour, speed and levels.')}
            >
              {trn('{n} clip, joined in order.', '{n} clips, joined in order.', p.clips)}
            </p>
          )}
        </Section>}
        {p.hdr.show && (
          <Section title={tr('HDR')}>
            <Select
              label={tr('HDR')}
              value={p.hdr.keepAllowed ? p.hdrChoice : 'sdr'}
              onChange={(value) => p.onHdrChoice(value as HdrExportChoice)}
              isDisabled={!p.hdr.keepAllowed}
              options={[
                { value: 'keep', label: tr('Keep HDR'), hint: tr('10-bit HDR, best on HDR screens and YouTube') },
                { value: 'sdr', label: tr('SDR'), hint: tr('Plays the same everywhere') },
              ]}
              className="w-full"
            />
            {p.hdr.note && <p className="mt-2 text-[12px] leading-snug text-muted">{p.hdr.note}</p>}
          </Section>
        )}
        <Section title={tr('File name')}>
          <input
            id="export-name"
            aria-label={tr('File name of the saved copy')}
            className="field w-full"
            value={p.name}
            onChange={(event) => p.onName(event.target.value)}
            aria-invalid={!!p.nameError}
            aria-describedby={p.nameError ? 'export-name-error' : 'export-name-hint'}
            spellCheck={false}
            autoComplete="off"
          />
          {p.nameError
            ? <p id="export-name-error" className="mt-2 text-[13px] leading-snug text-warn">{p.nameError}</p>
            : <p id="export-name-hint" className="mt-2 text-[12px] leading-snug text-faint" title={tr('.mp4 is added when it is left off.')}>{tr('Saved beside the original as .mp4')}</p>}
        </Section>
        {p.warning && <p className="px-3 py-3 text-[13px] leading-snug text-warn">{p.warning}</p>}
      </div>
      <div className="editor-actions flex shrink-0 flex-col gap-1.5 border-t border-line px-4 py-2.5">
        {p.done && (
          <div className="flex flex-wrap items-center gap-x-2 border border-line bg-canvas px-3 py-2 text-[13px]">
            <div className="flex min-w-[180px] flex-1 items-center gap-2">
              {/* G11: completion pops a check from 0.6 to 1 (bx-check-pop). */}
              <span className="bx-check-pop inline-flex items-center gap-1 bg-accent px-1.5 text-[13px] font-bold leading-[18px] text-on-accent"><Icon name="check" size={12} />{tr('saved')}</span>
              <span className="truncate font-bold text-ink" title={p.done}>{fileName(p.done)}</span>
            </div>
            <div className="flex flex-wrap gap-1">
              {p.doneShareable && <Button icon="share" variant="ghost" isDisabled={!p.shareable} onPress={p.onShare}>{tr('Share')}</Button>}
              <Button icon="folder" variant="ghost" onPress={p.onShow}>{tr('Show')}</Button>
              <Button icon="copy" variant="ghost" onPress={p.onCopy}>{tr('Copy')}</Button>
            </div>
            {p.doneStale && <div className="w-full text-muted">{tr('Your edit has changed since this save.')}</div>}
          </div>
        )}
        {p.progress.length > 0 ? (
          <div className="border-2 border-accent bg-canvas p-3">
            {p.progress.map((entry) => (
              <div key={entry.id} className="mb-2 last:mb-0">
                <div className="flex items-center justify-between text-[14px] font-bold text-accent">
                  <span>{trf('Saving… {percent}%', { percent: Math.round(entry.value * 100) })}</span>
                  <button type="button" onClick={() => p.onCancel(entry.id)} className="text-[13px] text-muted hover:text-ink">{tr('Cancel')}</button>
                </div>
                <div className="cells mt-2 h-[8px] overflow-hidden">
                  {/* G11: the bar moves by scaleX, eased on the base token (a transform, not a width). */}
                  <div className="cells-on h-full w-full origin-left transition-transform [transition-duration:var(--bx-dur-base)] [transition-timing-function:var(--bx-ease-out)]" style={{ transform: `scaleX(${entry.value})` }} />
                </div>
              </div>
            ))}
          </div>
        ) : (
          <>
            <div className="flex flex-wrap gap-2">
            <button type="button" className="editor-save flex-1 justify-center whitespace-nowrap" disabled={!p.exportable || p.busy || !!p.nameError} title={tr('Save a copy (Ctrl+S)')} onClick={() => p.onSave(false)}><Icon name="save" size={15} />{tr('Save a copy')}{p.estimate > 0 && <span className="num opacity-70" title={tr('About this large. Easy footage comes out smaller.')}>≈ {sizeText(p.estimate)}</span>}</button>
            <button type="button" className="editor-tool is-outline flex-1 justify-center whitespace-nowrap" disabled={!p.exportable || p.busy || !!p.nameError} onClick={() => p.onSave(true)}><Icon name="share" size={15} />{tr('Save & share')}</button>
            </div>
            {p.canReplace && <Button variant="ghost" isDisabled={!p.exportable || p.busy} onPress={p.onReplace}>{tr('Replace original…')}</Button>}
            {!p.clipsDir && <div className="text-[13px] text-warn">{tr('The clips folder is unavailable. Check the engine connection.')}</div>}
          </>
        )}
      </div>
    </div>
  )
}
