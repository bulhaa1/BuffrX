// Editor keyboard shortcuts reference dialogs: shared calm card layout and framed keycaps matching
// BuffrX's native Keybinds sheet (src/engine/ui/ui_parts.cpp).

import clsx from 'clsx'
import { useEffect, useRef } from 'react'
import { Button, DialogBox } from '../components/ui'
import { SHORTCUTS, type Shortcut } from '../lib/editor_keys'
import { tr } from '../lib/l10n.ts'

/** Splits a shortcut string (`Shift+← / →`, `Ctrl+Shift+S`, `+ / -`) into individual keycap tokens. */
function splitChordParts(choice: string): string[] {
  const trimmed = choice.trim()
  if (trimmed === '+') return ['+']
  return trimmed.split('+').map((part) => part.trim()).filter(Boolean)
}

function KeyCaps({ keys, accent = false }: { keys: string; accent?: boolean }) {
  const choices = keys.split(' / ')
  return (
    <span className="inline-flex shrink-0 items-center gap-1 whitespace-nowrap">
      {choices.map((choice, ci) => {
        const parts = splitChordParts(choice)
        return (
          <span key={`${choice}-${ci}`} className="inline-flex items-center gap-1">
            {ci > 0 && <span className="px-0.5 text-[11px] text-faint">/</span>}
            {parts.map((part, pi) => (
              <span key={`${part}-${pi}`} className="inline-flex items-center gap-1">
                {pi > 0 && <span className="px-0.5 text-[11px] text-faint">+</span>}
                <kbd
                  className={clsx(
                    'num inline-flex h-[20px] min-w-[24px] items-center justify-center border px-1.5 text-[11px] font-bold leading-none',
                    accent
                      ? 'border-[color-mix(in_srgb,var(--bx-acc)_55%,transparent)] bg-[color-mix(in_srgb,var(--bx-acc)_14%,transparent)] text-accent'
                      : 'border-line-strong bg-surface text-ink',
                  )}
                >
                  {part}
                </kbd>
              </span>
            ))}
          </span>
        )
      })}
    </span>
  )
}

export interface ShortcutGroup {
  group: string
  accent?: boolean
  items: Pick<Shortcut, 'keys' | 'label'>[]
}

function KeybindCardsDialog({
  isOpen,
  onClose,
  title,
  subtitle,
  left,
  right,
  footerHint,
}: {
  isOpen: boolean
  onClose: () => void
  title: string
  subtitle: string
  left: ShortcutGroup[]
  right: ShortcutGroup[]
  footerHint: string
}) {
  const closeRef = useRef(onClose)
  closeRef.current = onClose
  // The footer says ? or F1 toggles the list; the page's own key handler steps aside while a dialog has focus.
  useEffect(() => {
    if (!isOpen) return
    const onKey = (event: KeyboardEvent) => {
      if (event.key !== '?' && event.key !== 'F1') return
      event.preventDefault()
      event.stopPropagation()
      closeRef.current()
    }
    window.addEventListener('keydown', onKey, true)
    return () => window.removeEventListener('keydown', onKey, true)
  }, [isOpen])
  const renderCard = (section: ShortcutGroup) => (
    <section key={section.group} className="border border-line bg-canvas">
      <header className="flex h-[28px] items-center border-b border-line bg-[color-mix(in_srgb,var(--bx-surf)_72%,transparent)] px-3.5">
        <h4 className="text-[11px] font-bold tracking-wider text-muted">{section.group}</h4>
      </header>
      <dl className="divide-y divide-[color-mix(in_srgb,var(--bx-line)_45%,transparent)]">
        {section.items.map((row) => (
          <div
            key={`${row.label}-${row.keys}`}
            className="flex h-[32px] items-center justify-between gap-3 px-3.5 transition-colors hover:bg-raised/30"
          >
            <dt className="min-w-0 truncate text-[12px] text-ink">{row.label}</dt>
            <dd className="shrink-0">
              <KeyCaps keys={row.keys} accent={section.accent} />
            </dd>
          </div>
        ))}
      </dl>
    </section>
  )

  return (
    <DialogBox
      isOpen={isOpen}
      onClose={onClose}
      title={title}
      width={840}
      actions={
        <div className="flex w-full items-center justify-between gap-4 border-t border-line pt-3">
          <span className="text-[12px] text-muted">{footerHint}</span>
          <Button variant="primary" onPress={onClose}>{tr('Close')}</Button>
        </div>
      }
    >
      <div className="mb-3.5 flex items-center justify-between gap-4">
        <span className="text-[12px] text-muted">{subtitle}</span>
      </div>
      <div className="grid grid-cols-2 gap-4">
        <div className="flex flex-col gap-3.5">{left.map(renderCard)}</div>
        <div className="flex flex-col gap-3.5">{right.map(renderCard)}</div>
      </div>
    </DialogBox>
  )
}

export function ShortcutsDialog({ isOpen, onClose }: {
  isOpen: boolean
  onClose: () => void
}) {
  const playback = SHORTCUTS[0]
  const editing = SHORTCUTS[1]
  const wheel = SHORTCUTS[2]
  const timelineFiles = SHORTCUTS[3]
  return (
    <KeybindCardsDialog
      isOpen={isOpen}
      onClose={onClose}
      title={tr('Keybinds')}
      subtitle={tr('Keyboard shortcuts for playback, trimming, and the sequence timeline.')}
      footerHint={tr('Press ? or F1 anytime in the editor to toggle this list.')}
      left={[
        { ...playback, accent: true },
        { ...wheel, accent: false },
      ]}
      right={[
        { ...editing, accent: true },
        { ...timelineFiles, accent: false },
      ]}
    />
  )
}

const IMAGE_LEFT: ShortcutGroup[] = [
  {
    group: tr('Drawing tools'),
    accent: true,
    items: [
      { keys: 'V', label: tr('Select or move mark') },
      { keys: 'A', label: tr('Arrow') },
      { keys: 'R', label: tr('Box') },
      { keys: 'O', label: tr('Circle') },
      { keys: 'P', label: tr('Pen') },
      { keys: 'H', label: tr('Highlighter marker') },
      { keys: 'T', label: tr('Text label') },
      { keys: 'N', label: tr('Numbered step') },
      { keys: 'B', label: tr('Blur / pixelate hide') },
    ],
  },
]

const IMAGE_RIGHT: ShortcutGroup[] = [
  {
    group: tr('Canvas & zoom'),
    accent: false,
    items: [
      { keys: tr('Space + Drag'), label: tr('Pan canvas') },
      { keys: '+ / -', label: tr('Zoom in or out') },
      { keys: '0', label: tr('Fit image to view') },
      { keys: '1', label: tr('Actual size (100%)') },
      { keys: 'Esc', label: tr('Clear selection') },
    ],
  },
  {
    group: tr('Edit & files'),
    accent: true,
    items: [
      { keys: 'Delete', label: tr('Delete selected mark') },
      { keys: 'Ctrl+Z', label: tr('Undo') },
      { keys: 'Ctrl+Y', label: tr('Redo') },
      { keys: 'Ctrl+C', label: tr('Copy image to clipboard') },
      { keys: 'Ctrl+S', label: tr('Save a copy') },
      { keys: 'Ctrl+Shift+S', label: tr('Save and share') },
    ],
  },
]

export function ImageShortcutsDialog({ isOpen, onClose }: {
  isOpen: boolean
  onClose: () => void
}) {
  return (
    <KeybindCardsDialog
      isOpen={isOpen}
      onClose={onClose}
      title={tr('Keybinds')}
      subtitle={tr('Keyboard shortcuts for annotating, zooming, and saving screenshots.')}
      footerHint={tr('Press ? or F1 anytime in the screenshot editor to toggle this list.')}
      left={IMAGE_LEFT}
      right={IMAGE_RIGHT}
    />
  )
}
