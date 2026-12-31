// The screenshot editor: a rail of tools, the picture, and crop and colour beside it with the saves under them. What is
// drawn stays a mark that can be picked up again (lib/image_ops.ts); colour and crop sit on top and are applied when the
// picture is saved or copied. Nothing is kept until it is saved: a copy beside the picture, or over the original after a
// confirm.

import clsx from 'clsx'
import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { createPortal } from 'react-dom'
import { Icon, type IconName } from '../components/icons'
import { Button, DialogBox, IconButton, Segmented, Slider, Tabs } from '../components/ui'
import { engine } from '../lib/api'
import { mediaUrl, shell } from '../lib/bridge'
import { canShareSaved, shareThenLeave } from '../lib/editor-share'
import { copyFolder, editName, inFolder } from '../lib/filename'
import { fileName, stem } from '../lib/format'
import {
  boundsOfMark, handlesOf, markAt, moveHandle, moveMark, nextStep, paint, turnMark, turned,
  type Area, type Effect, type Mark, type Point, type Turn,
} from '../lib/image_ops'
import type { Crop } from '../lib/sequence'
import { saveScreenshot } from '../lib/shot_save'
import { attempt, saveToast, toast } from '../lib/store'
import { ASPECTS, CropOverlay, blobBase64, centredCrop, keepKeys, releaseTab, useFitted } from './editor-parts'
import { Section, Shape, Tiles } from './inspector-tabs'
import { ImageShortcutsDialog } from './ShortcutsDialog'
import { tr, trf } from '../lib/l10n.ts'

type Tool = 'select' | 'arrow' | 'box' | 'circle' | 'pen' | 'marker' | 'text' | 'step' | 'hide'

const TOOLS: { id: Tool; label: string; icon: IconName; key: string; hint: string }[] = [
  { id: 'select', label: tr('Select'), icon: 'cursor', key: 'v', hint: tr('Click a mark to move, resize, recolor or delete it.') },
  { id: 'arrow', label: tr('Arrow'), icon: 'arrow', key: 'a', hint: tr('Drag on the picture.') },
  { id: 'box', label: tr('Box'), icon: 'square', key: 'r', hint: tr('Drag on the picture.') },
  { id: 'circle', label: tr('Circle'), icon: 'circle', key: 'o', hint: tr('Drag on the picture.') },
  { id: 'pen', label: tr('Pen'), icon: 'edit', key: 'p', hint: tr('Drag on the picture.') },
  { id: 'marker', label: tr('Marker'), icon: 'marker', key: 'h', hint: tr('Drag over what to highlight.') },
  { id: 'text', label: tr('Text'), icon: 'text', key: 't', hint: tr('Click the picture, type, press Enter.') },
  { id: 'step', label: tr('Steps'), icon: 'step', key: 'n', hint: tr('Each click places the next number.') },
  { id: 'hide', label: tr('Hide'), icon: 'blur', key: 'b', hint: tr('Drag over what to hide.') },
]

const EFFECTS: { value: Effect; label: string }[] = [
  { value: 'mosaic', label: tr('Pixelate') },
  { value: 'blur', label: tr('Blur') },
  { value: 'solid', label: tr('Solid') },
]

/** Marking colours are part of the picture, not of the interface, so they are fixed whatever the theme. */
const COLORS = ['#ff4d5e', '#ffd23f', '#3ddc84', '#4da3ff', '#ffffff', '#111111']

/** Every size is per 1280 px of picture width, so a mark looks the same on a 1080p shot and a 4K one. */
const START_SIZES = { pen: 6, arrow: 6, box: 5, circle: 5, marker: 0, text: 34, step: 44, brush: 48, strength: 16 }
type Sizes = typeof START_SIZES

const FLAT = { brightness: 100, contrast: 100, saturation: 100 }
const MIN_ZOOM = 0.5
const MAX_ZOOM = 32

const clamp = (value: number, low: number, high: number) => Math.min(high, Math.max(low, value))

/** Everything that changes the picture is one undo history. The crop counts while a shape is chosen. */
interface Doc {
  turns: Turn[]
  marks: Mark[]
  adjust: typeof FLAT
  aspect: string
  crop: Crop
}
const EMPTY: Doc = { turns: [], marks: [], adjust: FLAT, aspect: 'off', crop: { x: 0, y: 0, width: 0, height: 0 } }
const ratioOf = (aspect: string) => ASPECTS.find((a) => a.value === aspect)?.ratio ?? null

const ADJUST = [
  { key: 'brightness', label: tr('Brightness'), track: 'linear-gradient(90deg, #111, #eee)' },
  { key: 'contrast', label: tr('Contrast'), track: undefined },
  { key: 'saturation', label: tr('Saturation'), track: 'linear-gradient(90deg, #777, #ff4d5e)' },
] as const

const TURNS = [
  { turn: 'ccw', icon: 'rotateCcw', label: tr('Left'), title: tr('Turn left') },
  { turn: 'cw', icon: 'rotateCw', label: tr('Right'), title: tr('Turn right') },
  { turn: 'h', icon: 'flipH', label: tr('Mirror'), title: tr('Flip left to right') },
  { turn: 'v', icon: 'flipV', label: tr('Flip'), title: tr('Flip top to bottom') },
] as const

/** What a drag on the picture is doing. */
type Drag =
  | { type: 'draw'; mark: Mark }
  | { type: 'move'; index: number; mark: Mark; from: Point }
  | { type: 'end'; index: number; mark: Mark; end: 0 | 1 }

export function ImageEditor({ path, clipsDir, libraryRoots, header, hover, clips, onBack, onDirtyChange, onShared }: {
  path: string
  clipsDir: string
  /** The library's folders (clips, screenshots, recordings): a copy goes beside its picture only inside one of them. */
  libraryRoots: string[]
  /** The titlebar's slot for the picture's name and the editor's main actions. */
  header: HTMLElement | null
  /** A file is over the window. */
  hover: boolean
  /** How many clips wait in the sequence behind this screenshot. */
  clips: number
  onBack: () => void
  /** True while the picture holds changes no save has written. */
  onDirtyChange: (dirty: boolean) => void
  /** The panel's Share sheet is open on this image: leave the editor for it. */
  onShared?: () => void
}) {
  const stage = useRef<HTMLDivElement>(null)
  const canvas = useRef<HTMLCanvasElement>(null)
  const typingInput = useRef<HTMLInputElement>(null)
  const [img, setImg] = useState<HTMLImageElement | null>(null)
  const [failed, setFailed] = useState(false)
  const [history, setHistory] = useState<{ past: Doc[]; doc: Doc; future: Doc[] }>({ past: [], doc: EMPTY, future: [] })
  const doc = history.doc
  const [selected, setSelected] = useState<number | null>(null)
  /** Bumped by every change to the drawing, so "is this save still current" never compares two pictures as equal. */
  const [version, setVersion] = useState(0)
  const [tab, setTab] = useState<'crop' | 'color'>('crop')
  const [tool, setTool] = useState<Tool>('arrow')
  const [color, setColor] = useState(COLORS[0])
  const [sizes, setSizes] = useState<Sizes>(START_SIZES)
  const [area, setArea] = useState<'brush' | 'box'>('box')
  const [help, setHelp] = useState(false)
  const [effect, setEffect] = useState<Effect>('mosaic')
  const [typing, setTyping] = useState<{ at: Point; value: string } | null>(null)
  // As in the clip editor: a shape other than Off shows its frame and the save uses it; Off undoes it.
  const { aspect, crop, adjust } = doc
  const [view, setView] = useState({ zoom: 1, x: 0, y: 0 })
  const [grab, setGrab] = useState<'idle' | 'ready' | 'panning'>('idle')
  const [busy, setBusy] = useState(false)
  // Replace original rewrites the picture and drops the marks: nothing may be drawn while it does.
  const [replacing, setReplacing] = useState(false)
  const replacingRef = useRef(replacing)
  replacingRef.current = replacing
  const saving = useRef(false)
  const [saved, setSaved] = useState<string | null>(null)
  const [savedSignature, setSavedSignature] = useState('')
  const [confirmReplace, setConfirmReplace] = useState(false)

  useEffect(() => {
    const image = new Image()
    image.crossOrigin = 'anonymous'
    image.onload = () => setImg(image)
    image.onerror = () => setFailed(true)
    image.src = mediaUrl(path)
  }, [path])

  const turns = doc.turns.join()
  const picture = useMemo(() => (img ? turned(img, turns ? (turns.split(',') as Turn[]) : []) : null), [img, turns])
  const natural = { width: picture?.width ?? 0, height: picture?.height ?? 0 }
  const cropOn = aspect !== 'off'
  const cropping = cropOn && natural.width > 0 && crop.width > 0 && (crop.width < natural.width || crop.height < natural.height)
  const cropShown = cropOn && tab === 'crop' && natural.width > 0
  // Off the Crop tab the stage shows what will be saved.
  const shown = cropping && !cropShown ? crop : { x: 0, y: 0, ...natural }
  const fitted = useFitted(stage, shown.width, shown.height)
  const scale = Math.max(1, natural.width / 1280)

  // ---------------------------------------------------------------- history

  /** The document as it was when the gesture in hand began: a whole drag or slider run is one step of undo. */
  const before = useRef<Doc | null>(null)
  const preview = (next: Doc) => {
    before.current ??= doc
    setHistory((h) => ({ ...h, doc: next }))
    setVersion((v) => v + 1)
  }
  const commit = (next: Doc) => {
    const from = before.current ?? doc
    before.current = null
    // A drag that ended where it began is not a step.
    if (JSON.stringify(from) === JSON.stringify(next)) return setHistory((h) => ({ ...h, doc: next }))
    setHistory((h) => ({ past: [...h.past.slice(-99), from], doc: next, future: [] }))
    setVersion((v) => v + 1)
  }
  const undo = () => {
    before.current = null
    setSelected(null)
    setHistory((h) => (h.past.length ? { past: h.past.slice(0, -1), doc: h.past[h.past.length - 1], future: [h.doc, ...h.future] } : h))
    setVersion((v) => v + 1)
  }
  const redo = () => {
    before.current = null
    setSelected(null)
    setHistory((h) => (h.future.length ? { past: [...h.past, h.doc], doc: h.future[0], future: h.future.slice(1) } : h))
    setVersion((v) => v + 1)
  }
  const add = (mark: Mark) => {
    commit({ ...doc, marks: [...doc.marks, mark] })
    setSelected(doc.marks.length)
  }
  const withMark = (index: number, mark: Mark): Doc => ({ ...doc, marks: doc.marks.map((m, i) => (i === index ? mark : m)) })
  const remove = () => {
    if (selected === null || !doc.marks[selected]) return
    commit({ ...doc, marks: doc.marks.filter((_, i) => i !== selected) })
    setSelected(null)
  }
  const transform = (turn: Turn) => {
    if (!picture) return
    const size = turn === 'cw' || turn === 'ccw' ? { width: natural.height, height: natural.width } : natural
    // The crop turns with the picture; a locked shape is centred again after a quarter turn, which would tip it over.
    const turnedCrop = !cropOn ? doc.crop
      : turn === 'h' ? { ...crop, x: natural.width - crop.x - crop.width }
        : turn === 'v' ? { ...crop, y: natural.height - crop.y - crop.height }
          : ratioOf(aspect) !== null ? centredCrop(size.width, size.height, ratioOf(aspect))
            : turn === 'cw' ? { x: natural.height - crop.y - crop.height, y: crop.x, width: crop.height, height: crop.width }
              : { x: crop.y, y: natural.width - crop.x - crop.width, width: crop.height, height: crop.width }
    commit({ ...doc, turns: [...doc.turns, turn], marks: doc.marks.map((mark) => turnMark(mark, turn, natural.width, natural.height)), crop: turnedCrop })
  }
  const shape = (value: string) => {
    if (picture) commit({ ...doc, aspect: value, crop: value === 'off' ? EMPTY.crop : centredCrop(natural.width, natural.height, ratioOf(value)) })
  }
  const settle = () => {
    if (before.current) commit(doc)
  }

  const chosen = selected === null ? null : (doc.marks[selected] ?? null)

  // ---------------------------------------------------------------- the picture

  const dragging = useRef<Drag | null>(null)
  const textStart = useRef<Point | null>(null)
  const typed = (): Mark | null => (typing?.value.trim() ? { kind: 'text', color, size: sizes.text * scale, at: typing.at, text: typing.value } : null)
  /** The picture with its marks, and whatever is being drawn or typed. */
  const repaint = () => {
    const element = canvas.current
    if (!element || !picture) return
    const drag = dragging.current
    const extra = drag?.type === 'draw' ? drag.mark : typed()
    paint(element, picture, extra ? [...doc.marks, extra] : doc.marks)
  }
  useEffect(repaint, [picture, doc, typing, color, sizes.text]) // eslint-disable-line react-hooks/exhaustive-deps

  const toPicture = (event: React.PointerEvent): Point => {
    const rect = canvas.current!.getBoundingClientRect()
    return { x: ((event.clientX - rect.left) / rect.width) * natural.width, y: ((event.clientY - rect.top) / rect.height) * natural.height }
  }
  /** Picture pixels to one screen pixel. */
  const perPixel = () => shown.width / Math.max(1, fitted.width * view.zoom)

  const newMark = (at: Point): Mark => {
    if (tool === 'pen') return { kind: 'pen', color, width: sizes.pen * scale, points: [at] }
    if (tool === 'marker') return { kind: 'marker', color, from: at, to: at }
    if (tool === 'hide') {
      const hidden: Area = area === 'brush' ? { type: 'brush', points: [at], width: sizes.brush * scale } : { type: 'box', from: at, to: at }
      return { kind: 'obscure', effect, strength: sizes.strength * scale, color, area: hidden }
    }
    return { kind: tool as 'arrow' | 'box' | 'circle', color, width: sizes[tool as 'arrow' | 'box' | 'circle'] * scale, from: at, to: at }
  }

  const onDown = (event: React.PointerEvent) => {
    if (event.button !== 0 || !picture) return
    const at = toPicture(event)
    event.currentTarget.setPointerCapture(event.pointerId)
    const slack = 8 * perPixel()
    // The selected mark's ends can be grabbed with any tool.
    const ends = chosen && handlesOf(chosen)
    const end = ends?.findIndex((p) => Math.hypot(p.x - at.x, p.y - at.y) <= 10 * perPixel()) ?? -1
    if (selected !== null && chosen && end >= 0) {
      dragging.current = { type: 'end', index: selected, mark: chosen, end: end as 0 | 1 }
      return
    }
    if (tool === 'select') {
      const index = markAt(doc.marks, at, slack)
      setSelected(index < 0 ? null : index)
      if (index >= 0) dragging.current = { type: 'move', index, mark: doc.marks[index], from: at }
      return
    }
    setSelected(null)
    if (tool === 'text') {
      // The text box opens when the button is released: opening it now would hand focus to the picture, which closes it again.
      textStart.current = at
      return
    }
    if (tool === 'step') return add({ kind: 'step', color, size: sizes.step * scale, at, n: nextStep(doc.marks) })
    dragging.current = { type: 'draw', mark: newMark(at) }
    repaint()
  }
  const onMove = (event: React.PointerEvent) => {
    const drag = dragging.current
    if (!drag) return
    const at = toPicture(event)
    if (drag.type === 'move') return preview(withMark(drag.index, moveMark(drag.mark, at.x - drag.from.x, at.y - drag.from.y)))
    if (drag.type === 'end') return preview(withMark(drag.index, moveHandle(drag.mark, drag.end, at)))
    const mark = drag.mark
    if (mark.kind === 'pen') mark.points.push(at)
    else if (mark.kind === 'obscure') {
      if (mark.area.type === 'brush') mark.area.points.push(at)
      else mark.area.to = at
    } else if (mark.kind !== 'step' && mark.kind !== 'text') mark.to = at
    repaint()
  }
  const onUp = () => {
    if (textStart.current) {
      const at = textStart.current
      textStart.current = null
      finishText(true)
      setTyping({ at, value: '' })
      return
    }
    const drag = dragging.current
    dragging.current = null
    if (!drag) return
    if (drag.type !== 'draw') {
      if (before.current) commit(doc)
      return
    }
    const mark = drag.mark
    const box = boundsOfMark(mark)
    // A click that drew nothing is not a mark.
    const tiny = mark.kind !== 'pen' && !(mark.kind === 'obscure' && mark.area.type === 'brush') && Math.max(box.width, box.height) < 10 * scale
    if (tiny) repaint()
    else add(mark)
  }
  const finishText = (keep: boolean) => {
    const mark = typed()
    setTyping(null)
    if (keep && mark) add(mark)
  }
  // The text box takes the keyboard as soon as it exists.
  const typingOpen = typing !== null
  useEffect(() => {
    if (typingOpen) typingInput.current?.focus()
  }, [typingOpen])

  // ---------------------------------------------------------------- crop, colour, and keeping it all

  const ratio = ratioOf(aspect)
  const graded = adjust.brightness !== 100 || adjust.contrast !== 100 || adjust.saturation !== 100
  const filter = graded ? `brightness(${adjust.brightness}%) contrast(${adjust.contrast}%) saturate(${adjust.saturation}%)` : 'none'
  const changed = doc.marks.length > 0 || doc.turns.length > 0 || cropping || filter !== 'none'
  const signature = JSON.stringify([version, cropping && crop, filter])
  const signatureRef = useRef(signature)
  signatureRef.current = signature

  const dirty = changed && savedSignature !== signature
  useEffect(() => onDirtyChange(dirty), [dirty, onDirtyChange])
  useEffect(() => () => onDirtyChange(false), [onDirtyChange])

  // ---------------------------------------------------------------- zoom

  /** A pan that keeps the picture from leaving the stage altogether. */
  const keep = (next: { zoom: number; x: number; y: number }) => {
    if (next.zoom <= 1) return { zoom: next.zoom, x: 0, y: 0 }
    const reach = { x: (fitted.width * next.zoom) / 2, y: (fitted.height * next.zoom) / 2 }
    return { zoom: next.zoom, x: clamp(next.x, -reach.x, reach.x), y: clamp(next.y, -reach.y, reach.y) }
  }
  /** Zoom by a factor (or to the fit, or to one picture pixel per screen pixel), around a point of the screen. */
  const zoomBy = (how: number | 'fit' | 'actual', point?: { x: number; y: number }) => {
    if (how === 'fit') return setView({ zoom: 1, x: 0, y: 0 })
    setView((current) => {
      const zoom = clamp(how === 'actual' ? shown.width / Math.max(1, fitted.width) : current.zoom * how, MIN_ZOOM, MAX_ZOOM)
      const rect = stage.current?.getBoundingClientRect()
      const at = rect && point ? { x: point.x - (rect.left + rect.width / 2), y: point.y - (rect.top + rect.height / 2) } : { x: 0, y: 0 }
      const by = zoom / current.zoom
      return keep({ zoom, x: at.x - by * (at.x - current.x), y: at.y - by * (at.y - current.y) })
    })
  }
  const zoomRef = useRef(zoomBy)
  zoomRef.current = zoomBy
  // The wheel zooms around the pointer; a native listener, because React's own is passive and cannot stop the page scrolling.
  useEffect(() => {
    const element = stage.current
    if (!element) return
    const wheel = (event: WheelEvent) => {
      event.preventDefault()
      zoomRef.current(Math.exp(-event.deltaY * (event.deltaMode === 1 ? 16 : 1) * 0.0015), { x: event.clientX, y: event.clientY })
    }
    element.addEventListener('wheel', wheel, { passive: false })
    return () => element.removeEventListener('wheel', wheel)
  }, [])
  // Pan: the middle button, or Space and the left one, so neither the crop frame nor a drawing tool is in the way.
  const spaceHeld = useRef(false)
  const panning = useRef<{ x: number; y: number; from: { x: number; y: number } } | null>(null)
  const percent = Math.round((shown.width ? fitted.width / shown.width : 1) * view.zoom * 100)
  // Another shape on the stage starts fitted: an old pan would leave it off to one side.
  useEffect(() => setView({ zoom: 1, x: 0, y: 0 }), [shown.width, shown.height])

  // ---------------------------------------------------------------- saving

  /** The picture as it is saved: cropped, then coloured. */
  const render = (): HTMLCanvasElement => {
    const full = document.createElement('canvas')
    paint(full, picture!, doc.marks)
    const from = cropping ? crop : { x: 0, y: 0, width: full.width, height: full.height }
    const out = document.createElement('canvas')
    out.width = from.width
    out.height = from.height
    const context = out.getContext('2d')!
    context.filter = filter
    context.drawImage(full, from.x, from.y, from.width, from.height, 0, 0, from.width, from.height)
    return out
  }

  // The panel draws the sheet; the editor leaves only after the engine accepted the file, so a refused share
  // does not take the person away from the picture.
  const shareFile = useCallback((file: string) => {
    void attempt(tr('The share sheet did not open'),
                 () => shareThenLeave(() => engine.share(file), () => onShared?.()))
  }, [onShared])

  const save = async (replace: boolean, share = false) => {
    if (saving.current || !picture || (!replace && !clipsDir)) return
    saving.current = true
    setBusy(true)
    setReplacing(replace)
    let swapping = false
    try {
      const jpeg = /\.jpe?g$/i.test(path)
      let data = ''
      // The signature is read before the picture is encoded: the file this save writes is that picture, never
      // an edit made while the write is in flight.
      const { written: target, saved: at, current } = await saveScreenshot({
        signature: () => signatureRef.current,
        write: async () => {
          data = await blobBase64(render(), jpeg ? 'image/jpeg' : 'image/png')
          // Beside the picture it was made from, so a game's screenshots and their edits stay together.
          const desired = replace ? path : inFolder(copyFolder(path, clipsDir, libraryRoots), `${editName(stem(path))}.${jpeg ? 'jpg' : 'png'}`)
          // `bytesBase64`, not `bytes_base64`: Tauri reads a command's parameters in camelCase.
          return await shell<string>('write_image', { path: desired, bytesBase64: data, replace })
        },
      })
      setSaved(target)
      setSavedSignature(at)
      saveToast(replace ? tr('Original replaced') : tr('Saved'), fileName(target))
      void engine.notifyLibrary().catch(() => undefined)
      if (replace) {
        // The file now holds the edit: keeping the marks would draw them on it a second time.
        const next = new Image()
        swapping = true
        next.onerror = () => setReplacing(false)
        next.onload = () => {
          setReplacing(false)
          setImg(next)
          setHistory({ past: [], doc: EMPTY, future: [] })
          setSelected(null)
        }
        next.src = `data:image/${jpeg ? 'jpeg' : 'png'};base64,${data}`
      } else if (share) {
        if (canShareSaved(at, current, true)) shareFile(target)
        else toast('info', tr('Image saved'), tr('Your edit changed while saving. Save it again to share the latest version.'))
      }
    } catch (error) {
      toast('error', tr('The image was not saved'), error instanceof Error ? error.message : String(error))
    } finally {
      saving.current = false
      setBusy(false)
      if (!swapping) setReplacing(false)
    }
  }

  const copy = async () => {
    if (!picture) return
    try {
      const canvas = render()
      try {
        const blob = new Promise<Blob>((resolve, reject) => canvas.toBlob((b) => (b ? resolve(b) : reject(new Error(tr('the image could not be encoded')))), 'image/png'))
        await navigator.clipboard.write([new ClipboardItem({ 'image/png': blob })])
      } catch {
        const url = canvas.toDataURL('image/png')
        const comma = url.indexOf(',')
        if (comma < 0) throw new Error(tr('the image could not be encoded'))
        await shell('copy_image', { bytesBase64: url.slice(comma + 1) })
      }
      toast('success', tr('Picture copied'))
    } catch (error) {
      toast('error', tr('The picture was not copied'), error instanceof Error ? error.message : String(error))
    }
  }

  // ---------------------------------------------------------------- keys

  const pickTool = (next: Tool) => {
    finishText(true)
    setTool(next)
    if (next !== 'select') setSelected(null)
    // The crop frame covers the picture: a tool puts it away.
    if (cropShown) setTab('color')
  }
  const actions = useRef({ undo, redo, remove, save, copy, pickTool })
  actions.current = { undo, redo, remove, save, copy, pickTool }
  useEffect(() => {
    const typingNow = (event: KeyboardEvent) => {
      const target = event.target instanceof Element ? event.target : null
      if (target?.closest('input:not([type="range"]), textarea, select, [role="dialog"], [role="menu"], [role="listbox"]')) return true
      // A slider or a tab keeps only the keys that move it: tools, Space and Undo still work after using one.
      return /^(Arrow|Home|End|Page)/.test(event.key) && !!target?.closest('input[type="range"], [role="slider"], [role="tab"]')
    }
    const onKey = (event: KeyboardEvent) => {
      if (replacingRef.current) return
      if (typingNow(event)) return
      // Space and Enter belong to a focused control: a button must still be pressable from the keyboard.
      const focused = event.target instanceof Element ? event.target : null
      if ((event.key === ' ' || event.key === 'Enter') && focused?.closest('button, a, [role="button"], summary')) return
      if (event.key === ' ') {
        event.preventDefault()
        spaceHeld.current = true
        setGrab((now) => (now === 'panning' ? now : 'ready'))
        return
      }
      const key = event.key.toLowerCase()
      if (event.ctrlKey || event.metaKey) {
        if (key === 'z' && !event.shiftKey) actions.current.undo()
        else if (key === 'y' || (key === 'z' && event.shiftKey)) actions.current.redo()
        else if (key === 's') void actions.current.save(false, event.shiftKey)
        else if (key === 'c') void actions.current.copy()
        else return
        event.preventDefault()
        return
      }
      if (event.altKey) return
      if (event.key === '+' || event.key === '=') zoomRef.current(1.25)
      else if (event.key === '-' || event.key === '_') zoomRef.current(0.8)
      else if (event.key === '0') zoomRef.current('fit')
      else if (event.key === '1') zoomRef.current('actual')
      else if (event.key === '?' || event.key === 'F1') setHelp((open) => !open)
      else if (event.key === 'Delete' || event.key === 'Backspace') actions.current.remove()
      else if (event.key === 'Escape') setSelected(null)
      else {
        const next = TOOLS.find((entry) => entry.key === key)
        if (!next) return
        actions.current.pickTool(next.id)
      }
      event.preventDefault()
    }
    const onKeyUp = (event: KeyboardEvent) => {
      if (event.key !== ' ') return
      spaceHeld.current = false
      setGrab((now) => (now === 'panning' ? now : 'idle'))
    }
    window.addEventListener('keydown', onKey)
    window.addEventListener('keyup', onKeyUp)
    return () => {
      window.removeEventListener('keydown', onKey)
      window.removeEventListener('keyup', onKeyUp)
    }
  }, [])

  // ---------------------------------------------------------------- the option bar

  // What the bar's controls act on: the selected mark, or what the chosen tool will draw next.
  const hidden = chosen?.kind === 'obscure' ? chosen : null
  const showEffect = hidden ? true : !chosen && tool === 'hide'
  const currentEffect = hidden?.effect ?? effect
  const showColor = showEffect ? currentEffect === 'solid' : chosen ? true : tool !== 'select'
  const currentColor = chosen?.color ?? color
  const sizeKey: keyof Sizes | null = showEffect
    ? currentEffect === 'solid' ? null : 'strength'
    : chosen
      ? chosen.kind === 'marker' || chosen.kind === 'obscure' ? null : chosen.kind
      : tool === 'select' || tool === 'marker' || tool === 'hide' ? null : tool
  const sizeRange = sizeKey === 'text' ? [12, 120] : sizeKey === 'step' ? [24, 120] : sizeKey === 'strength' ? [4, 60] : [1, 30]
  const sizeOf = (): number => {
    if (chosen && sizeKey) {
      const value = chosen.kind === 'obscure' ? chosen.strength : chosen.kind === 'text' || chosen.kind === 'step' ? chosen.size : chosen.kind === 'marker' ? 0 : chosen.width
      return Math.round(value / scale)
    }
    return sizeKey ? sizes[sizeKey] : 0
  }
  const resized = (value: number): Mark | null => {
    if (!chosen) return null
    if (chosen.kind === 'obscure') return { ...chosen, strength: value * scale }
    if (chosen.kind === 'text' || chosen.kind === 'step') return { ...chosen, size: value * scale }
    return chosen.kind === 'marker' ? null : { ...chosen, width: value * scale }
  }
  const setSize = (value: number, done: boolean) => {
    if (sizeKey) setSizes((current) => ({ ...current, [sizeKey]: value }))
    const mark = resized(value)
    if (!mark || selected === null) return
    if (done) commit(withMark(selected, mark))
    else preview(withMark(selected, mark))
  }
  const pickColor = (value: string) => {
    setColor(value)
    if (chosen && selected !== null) commit(withMark(selected, { ...chosen, color: value }))
  }
  const pickEffect = (value: Effect) => {
    setEffect(value)
    if (hidden && selected !== null) commit(withMark(selected, { ...hidden, effect: value }))
  }

  const cropTab = (
    <div className="editor-sections">
      <Section title={tr('Crop')} aside={<span className="num text-[12px] text-muted">{cropping ? `${crop.width}×${crop.height}` : `${natural.width}×${natural.height}`}</span>}>
        <Tiles
          label={tr('Crop shape')}
          value={aspect}
          onChange={shape}
          options={ASPECTS.map((a) => ({ value: a.value, label: a.label, art: <Shape ratio={a.ratio ?? (natural.width / natural.height || 16 / 9)} dashed={a.ratio === null} /> }))}
        />
        {cropOn && <div className="mt-2 text-[12px] text-muted">{tr('Drag the frame on the picture.')}</div>}
      </Section>
      <Section title={tr('Turn')}>
        <div className="grid grid-cols-4 gap-1.5">
          {TURNS.map((entry) => (
            <button type="button" key={entry.turn} title={entry.title} aria-label={entry.title} disabled={!picture} className="editor-tile" onClick={() => transform(entry.turn)}>
              <span className="grid h-7 place-items-center"><Icon name={entry.icon} size={18} /></span>
              <b>{entry.label}</b>
            </button>
          ))}
        </div>
      </Section>
    </div>
  )

  const colorTab = (
    <div className="editor-sections">
      <Section title={tr('Color')} aside={<Button variant="ghost" icon="refresh" className="h-6" isDisabled={!graded} onPress={() => commit({ ...doc, adjust: FLAT })}>{tr('Reset')}</Button>}>
        <div className="flex flex-col gap-2.5">
          {ADJUST.map(({ key, label, track }) => {
            const off = adjust[key] - 100
            const set = (value: number) => ({ ...doc, adjust: { ...adjust, [key]: value } })
            return (
              <div key={key} onDoubleClick={() => commit(set(100))}>
                <div className="flex items-baseline justify-between">
                  <span className={clsx('text-[12px] font-bold', off ? 'text-ink' : 'text-muted')}>{label}</span>
                  <span className={clsx('num text-[12px] font-bold', off ? 'text-accent' : 'text-faint')}>{off > 0 ? `+${off}` : off}</span>
                </div>
                <Slider label={label} value={adjust[key]} min={0} max={200} step={5} centred track={track} onChange={(value) => preview(set(value))} onCommit={(value) => commit(set(value))} />
              </div>
            )
          })}
        </div>
      </Section>
    </div>
  )

  const drawing = !replacing && !cropShown && grab === 'idle'
  const bounds = chosen ? boundsOfMark(chosen) : null
  const percentX = (x: number) => `${(x / natural.width) * 100}%`
  const percentY = (y: number) => `${(y / natural.height) * 100}%`

  return (
    <div inert={replacing} onMouseDown={keepKeys} onClickCapture={releaseTab} className="editor-workspace shot-shell h-full min-h-0">
      <div className="pane flex min-h-0 flex-col items-stretch gap-0.5 overflow-y-auto px-1 pb-1 pt-3" role="toolbar" aria-label={tr('Drawing tools')} aria-orientation="vertical">
        {TOOLS.map((entry) => (
          <button
            type="button"
            key={entry.id}
            title={`${entry.label} (${entry.key.toUpperCase()})`}
            aria-pressed={tool === entry.id}
            onClick={() => pickTool(entry.id)}
            className={clsx('flex shrink-0 flex-col items-center gap-1 py-1.5 text-[10px] font-bold', tool === entry.id ? 'bg-accent text-on-accent' : 'text-muted hover:bg-raised hover:text-ink')}
          >
            <Icon name={entry.icon} size={16} />
            {entry.label}
          </button>
        ))}
      </div>

      <div data-drop className={clsx('pane flex min-h-0 min-w-0 flex-col pt-3', hover && 'is-focused')}>
        <h3 className="pane-title">{tr('screenshot')}</h3>
        <div className="flex min-h-10 shrink-0 flex-wrap items-center gap-x-4 gap-y-1 border-b border-line px-3 py-1">
          {showEffect && (
            <>
              <Segmented label={tr('Hide with')} size="sm" className="editor-words" value={currentEffect} onChange={pickEffect} options={EFFECTS} />
              {!hidden && <Segmented label={tr('Area')} size="sm" className="editor-words" value={area} onChange={setArea} options={[{ value: 'box', label: tr('Box') }, { value: 'brush', label: tr('Brush') }]} />}
            </>
          )}
          {showColor && (
            <div className="flex gap-1.5">
              {COLORS.map((value) => (
                <button
                  type="button"
                  key={value}
                  aria-label={trf('Color {value}', { value })}
                  aria-pressed={currentColor === value}
                  onClick={() => pickColor(value)}
                  className={clsx('h-5 w-5 border', currentColor === value && 'outline outline-2 outline-offset-2 outline-accent')}
                  style={{ backgroundColor: value, borderColor: 'var(--bx-line-strong)' }}
                />
              ))}
            </div>
          )}
          {sizeKey && (
            <Slider label={sizeKey === 'strength' ? tr('Strength') : tr('Size')} value={sizeOf()} min={sizeRange[0]} max={sizeRange[1]} step={1} onChange={(v) => setSize(v, false)} onCommit={(v) => setSize(v, true)} format={String} className="w-[180px]" />
          )}
          {!hidden && !chosen && tool === 'hide' && area === 'brush' && (
            <Slider label={tr('Brush size')} value={sizes.brush} min={8} max={160} step={1} onChange={(v) => setSizes((s) => ({ ...s, brush: v }))} onCommit={(v) => setSizes((s) => ({ ...s, brush: v }))} format={String} className="w-[180px]" />
          )}
          {chosen?.kind === 'text' && selected !== null && (
            <input
              className="field min-w-[160px]"
              aria-label={tr('Text of the selected mark')}
              value={chosen.text}
              onChange={(event) => preview(withMark(selected, { ...chosen, text: event.target.value }))}
              onBlur={() => before.current && commit(doc)}
              onKeyDown={(event) => event.key === 'Enter' && event.currentTarget.blur()}
            />
          )}
          {chosen ? (
            <button type="button" className="editor-tool" title={tr('Delete this mark (Delete)')} onClick={remove}><Icon name="trash" size={15} />{tr('Delete')}</button>
          ) : (
            !showColor && !showEffect && <span className="text-[12px] text-muted">{TOOLS.find((entry) => entry.id === tool)?.hint}</span>
          )}
          <div className="flex-1" />
          <div className="flex items-center gap-0.5">
            <IconButton icon="zoomOut" label={tr('Zoom out (-)')} isDisabled={!picture || view.zoom <= MIN_ZOOM} onPress={() => zoomBy(0.8)} />
            <button type="button" title={tr('Fit the picture (0)')} onClick={() => zoomBy('fit')} className="num h-7 min-w-[52px] px-1 text-[13px] font-bold text-ink hover:bg-raised">{percent}%</button>
            <IconButton icon="zoomIn" label={tr('Zoom in (+)')} isDisabled={!picture || view.zoom >= MAX_ZOOM} onPress={() => zoomBy(1.25)} />
            <button type="button" title={tr('Actual size, one picture pixel to a screen pixel (1)')} onClick={() => zoomBy('actual')} className="num h-7 px-1.5 text-[13px] text-muted hover:bg-raised hover:text-ink">1:1</button>
          </div>
          <button type="button" className="editor-tool" title={tr('Close the screenshot and return to the clips')} onClick={onBack}>
            <Icon name="chevronLeft" size={15} />{clips > 0 ? trf('Back to clips ({clips})', { clips }) : tr('Back')}
          </button>
        </div>
        <div
          ref={stage}
          className="relative min-h-0 min-w-0 flex-1 overflow-hidden p-4"
          style={{ cursor: grab === 'panning' ? 'grabbing' : grab === 'ready' ? 'grab' : undefined }}
          onPointerDownCapture={(event) => {
            if (!(event.button === 1 || (event.button === 0 && spaceHeld.current))) return
            event.preventDefault()
            event.stopPropagation()
            try { event.currentTarget.setPointerCapture(event.pointerId) } catch { /* a pointer that is not held */ }
            panning.current = { x: event.clientX, y: event.clientY, from: { x: view.x, y: view.y } }
            setGrab('panning')
          }}
          onPointerMove={(event) => {
            const start = panning.current
            if (start) setView((current) => keep({ zoom: current.zoom, x: start.from.x + event.clientX - start.x, y: start.from.y + event.clientY - start.y }))
          }}
          onPointerUp={() => {
            if (!panning.current) return
            panning.current = null
            setGrab(spaceHeld.current ? 'ready' : 'idle')
          }}
        >
          {failed ? (
            <div className="grid h-full w-full place-items-center text-muted">{tr('This image could not be shown.')}</div>
          ) : (
            <div
              className="absolute left-1/2 top-1/2"
              style={{ width: fitted.width * view.zoom, height: fitted.height * view.zoom, transform: `translate(calc(-50% + ${view.x}px), calc(-50% + ${view.y}px))`, transition: panning.current ? 'none' : 'width var(--bx-dur-fast) var(--bx-ease-out), height var(--bx-dur-fast) var(--bx-ease-out), transform var(--bx-dur-fast) var(--bx-ease-out)' }}
            >
              <div className="absolute" style={{ width: `${(natural.width / shown.width) * 100 || 100}%`, height: `${(natural.height / shown.height) * 100 || 100}%`, left: `${(-shown.x / shown.width) * 100 || 0}%`, top: `${(-shown.y / shown.height) * 100 || 0}%` }}>
              <canvas
                ref={canvas}
                className={clsx('absolute inset-0 h-full w-full touch-none', drawing && (tool === 'select' ? 'cursor-default' : 'cursor-crosshair'))}
                style={{ filter, imageRendering: percent >= 200 ? 'pixelated' : 'auto', pointerEvents: drawing ? 'auto' : 'none', clipPath: cropping && !cropShown ? `inset(${percentY(crop.y)} ${percentX(natural.width - crop.x - crop.width)} ${percentY(natural.height - crop.y - crop.height)} ${percentX(crop.x)})` : undefined }}
                onPointerDown={onDown}
                onPointerMove={onMove}
                onPointerUp={onUp}
                onPointerCancel={onUp}
              />
              {bounds && drawing && natural.width > 0 && (
                <>
                  <div className="pointer-events-none absolute border border-dashed border-accent" style={{ left: percentX(bounds.x), top: percentY(bounds.y), width: percentX(bounds.width), height: percentY(bounds.height) }} />
                  {handlesOf(chosen!)?.map((point, i) => (
                    <div key={i} className="pointer-events-none absolute h-[9px] w-[9px] -translate-x-1/2 -translate-y-1/2 border border-on-accent bg-accent" style={{ left: percentX(point.x), top: percentY(point.y) }} />
                  ))}
                </>
              )}
              {cropShown && (
                <div className="contents" onPointerUp={settle} onPointerCancel={settle} onKeyUp={settle}>
                  <CropOverlay frame={natural} crop={crop} onCrop={(next) => preview({ ...doc, crop: next })} ratio={ratio} />
                </div>
              )}
              {typing && (
                <input
                  ref={typingInput}
                  value={typing.value}
                  aria-label={tr('Text to place')}
                  placeholder={tr('Type, then Enter')}
                  onChange={(event) => setTyping({ ...typing, value: event.target.value })}
                  onKeyDown={(event) => {
                    if (event.key === 'Enter') finishText(true)
                    else if (event.key === 'Escape') finishText(false)
                    event.stopPropagation()
                  }}
                  onBlur={() => finishText(true)}
                  className="field absolute z-10 min-w-[180px] bx-pop-in"
                  style={{ left: percentX(typing.at.x), top: percentY(typing.at.y) }}
                />
              )}
              </div>
            </div>
          )}
        </div>
      </div>

      <aside className="pane editor-inspector flex min-h-0 shrink-0 flex-col">
        <h3 className="pane-title">{tr('picture')}</h3>
        <Tabs
          label={tr('Picture tools')}
          value={tab}
          onChange={setTab}
          className="mt-1"
          tabs={[
            { id: 'crop', label: tr('Crop'), icon: 'crop', content: cropTab },
            { id: 'color', label: tr('Color'), icon: 'palette', content: colorTab },
          ]}
        />
        <div className="editor-actions flex shrink-0 flex-col gap-2 border-t border-line p-4">
          <button type="button" className="editor-save justify-center" title={tr('Save a copy (Ctrl+S)')} disabled={!changed || busy || !clipsDir} onClick={() => void save(false)}><Icon name="save" size={15} />{busy ? tr('Saving…') : tr('Save a copy')}</button>
          <button type="button" className="editor-tool is-outline justify-center" title={tr('Save a copy and share it (Ctrl+Shift+S)')} disabled={!changed || busy || !clipsDir} onClick={() => void save(false, true)}><Icon name="share" size={15} />{tr('Save & share')}</button>
          {saved && savedSignature === signature && saved !== path && (
            <Button icon="share" onPress={() => shareFile(saved)}>{tr('Share saved image')}</Button>
          )}
          <Button variant="ghost" isDisabled={!changed || busy} onPress={() => setConfirmReplace(true)}>{tr('Replace original…')}</Button>
          {!clipsDir && <div className="text-[13px] text-warn">{tr('The clips folder is unavailable. Check the engine connection.')}</div>}
        </div>
      </aside>

      {header && createPortal(
        <>
          <span className="min-w-0 truncate text-[12px] text-muted" title={path}>
            <b className="text-ink">{stem(path)}</b> <span className="num ml-2">{natural.width}×{natural.height}</span>
          </span>
          <div className="flex-1" />
          <div className="editor-group">
            <IconButton icon="undo" label={tr('Undo (Ctrl+Z)')} isDisabled={!history.past.length || replacing} onPress={undo} />
            <IconButton icon="undo" label={tr('Redo (Ctrl+Y / Ctrl+Shift+Z)')} className="-scale-x-100" isDisabled={!history.future.length || replacing} onPress={redo} />
            <IconButton icon="keyboard" label={tr('Keyboard shortcuts (?)')} onPress={() => setHelp(true)} />
          </div>
          <button type="button" className="editor-tool" title={tr('Copy the picture (Ctrl+C)')} disabled={!picture} onClick={() => void copy()}><Icon name="copy" size={15} />{tr('Copy')}</button>
        </>,
        header,
      )}

      <DialogBox
        isOpen={confirmReplace}
        onClose={() => setConfirmReplace(false)}
        title={tr('Replace the original?')}
        actions={
          <>
            <Button variant="ghost" onPress={() => setConfirmReplace(false)}>{tr('Cancel')}</Button>
            <Button variant="danger" onPress={() => { setConfirmReplace(false); void save(true) }}>{tr('Replace')}</Button>
          </>
        }
      >
        {tr('The screenshot is overwritten with this edit. This cannot be undone.')}
      </DialogBox>
      <ImageShortcutsDialog isOpen={help} onClose={() => setHelp(false)} />
    </div>
  )
}
