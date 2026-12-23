// The screenshot editor's drawing. The picture is its file's pixels, turned and flipped, with a list of marks painted
// over it in order. A mark stays an object (in the turned picture's own pixels), so it can be picked up again: moved,
// resized, recoloured or deleted. Turning the picture turns the marks with it. Colour and crop are applied last, by
// the editor.

export interface Point {
  x: number
  y: number
}

export interface Rect {
  x: number
  y: number
  width: number
  height: number
}

/** A quarter turn either way, or a flip left to right (h) or top to bottom (v). */
export type Turn = 'cw' | 'ccw' | 'h' | 'v'

/** How a hidden area looks: a mosaic of blocks, a soft blur, or a solid colour. */
export type Effect = 'mosaic' | 'blur' | 'solid'

/** What an effect covers: a rectangle, or whatever a brush was painted over. */
export type Area = { type: 'box'; from: Point; to: Point } | { type: 'brush'; points: Point[]; width: number }

export type Mark =
  | { kind: 'pen'; color: string; width: number; points: Point[] }
  | { kind: 'arrow' | 'box' | 'circle'; color: string; width: number; from: Point; to: Point }
  | { kind: 'marker'; color: string; from: Point; to: Point }
  | { kind: 'step'; color: string; size: number; at: Point; n: number }
  | { kind: 'text'; color: string; size: number; at: Point; text: string }
  /** `strength` is the block size of a mosaic or the radius of a blur, in picture pixels; `color` fills a solid. */
  | { kind: 'obscure'; effect: Effect; strength: number; color: string; area: Area }

/** The rectangle two corners make, whichever way the pointer went, kept inside a w by h picture. */
export function boxOf(from: Point, to: Point, w = Infinity, h = Infinity): Rect {
  const x0 = Math.min(Math.max(0, Math.min(from.x, to.x)), w)
  const y0 = Math.min(Math.max(0, Math.min(from.y, to.y)), h)
  const x1 = Math.min(Math.max(0, Math.max(from.x, to.x)), w)
  const y1 = Math.min(Math.max(0, Math.max(from.y, to.y)), h)
  return { x: x0, y: y0, width: x1 - x0, height: y1 - y0 }
}

/** The box around some points, `r` wider on every side. */
function around(points: Point[], r = 0): Rect {
  let x0 = Infinity
  let y0 = Infinity
  let x1 = -Infinity
  let y1 = -Infinity
  for (const p of points) {
    x0 = Math.min(x0, p.x)
    y0 = Math.min(y0, p.y)
    x1 = Math.max(x1, p.x)
    y1 = Math.max(y1, p.y)
  }
  return { x: x0 - r, y: y0 - r, width: x1 - x0 + 2 * r, height: y1 - y0 + 2 * r }
}

const areaPoints = (area: Area): Point[] => (area.type === 'box' ? [area.from, area.to] : area.points)

/** The whole-pixel rectangle an area occupies in a w by h picture, `pad` pixels wider on every side. */
export function areaBounds(area: Area, w: number, h: number, pad = 0): Rect {
  const box = around(areaPoints(area), area.type === 'brush' ? area.width / 2 : 0)
  const left = Math.max(0, Math.floor(box.x - pad))
  const top = Math.max(0, Math.floor(box.y - pad))
  const right = Math.min(w, Math.ceil(box.x + box.width + pad))
  const bottom = Math.min(h, Math.ceil(box.y + box.height + pad))
  return { x: left, y: top, width: Math.max(0, right - left), height: Math.max(0, bottom - top) }
}

/** A line of the editor's mono face is about 0.6 em a character. */
const textSize = (text: string, size: number) => {
  const lines = text.split('\n')
  return { width: Math.max(...lines.map((line) => line.length)) * size * 0.6, height: lines.length * size * 1.2 }
}

export function boundsOfMark(mark: Mark): Rect {
  switch (mark.kind) {
    case 'pen': return around(mark.points, mark.width / 2)
    case 'arrow':
    case 'box':
    case 'circle': return around([mark.from, mark.to], mark.width / 2)
    case 'marker': return around([mark.from, mark.to])
    case 'step': return around([mark.at], mark.size / 2)
    case 'text': return { x: mark.at.x, y: mark.at.y, ...textSize(mark.text, mark.size) }
    case 'obscure': return around(areaPoints(mark.area), mark.area.type === 'brush' ? mark.area.width / 2 : 0)
  }
}

function toSegment(p: Point, a: Point, b: Point): number {
  const dx = b.x - a.x
  const dy = b.y - a.y
  const length = dx * dx + dy * dy
  const t = length ? Math.min(1, Math.max(0, ((p.x - a.x) * dx + (p.y - a.y) * dy) / length)) : 0
  return Math.hypot(p.x - a.x - t * dx, p.y - a.y - t * dy)
}

const toLine = (p: Point, points: Point[]) => (points.length === 1 ? toSegment(p, points[0], points[0]) : Math.min(...points.slice(1).map((b, i) => toSegment(p, points[i], b))))

const inside = (p: Point, r: Rect, slack: number) => p.x >= r.x - slack && p.x <= r.x + r.width + slack && p.y >= r.y - slack && p.y <= r.y + r.height + slack

/** Whether a press at `p` takes this mark, `slack` picture pixels wide of its ink. A box or a circle is taken by
 *  its outline, so what is inside it stays reachable. */
export function hitMark(mark: Mark, p: Point, slack: number): boolean {
  switch (mark.kind) {
    case 'pen': return toLine(p, mark.points) <= mark.width / 2 + slack
    case 'arrow': return toSegment(p, mark.from, mark.to) <= mark.width * 2 + slack
    case 'box': {
      const r = boxOf(mark.from, mark.to)
      const a = { x: r.x, y: r.y }
      const b = { x: r.x + r.width, y: r.y }
      const c = { x: r.x + r.width, y: r.y + r.height }
      const d = { x: r.x, y: r.y + r.height }
      return toLine(p, [a, b, c, d, a]) <= mark.width / 2 + slack
    }
    case 'circle': {
      const r = boxOf(mark.from, mark.to)
      const rx = r.width / 2 || 1
      const ry = r.height / 2 || 1
      return Math.abs(Math.hypot((p.x - r.x - rx) / rx, (p.y - r.y - ry) / ry) - 1) * Math.min(rx, ry) <= mark.width / 2 + slack
    }
    case 'step': return Math.hypot(p.x - mark.at.x, p.y - mark.at.y) <= mark.size / 2 + slack
    case 'obscure':
      if (mark.area.type === 'brush') return toLine(p, mark.area.points) <= mark.area.width / 2 + slack
      return inside(p, boundsOfMark(mark), slack)
    default: return inside(p, boundsOfMark(mark), slack)
  }
}

/** The topmost mark under a press, or -1. */
export function markAt(marks: Mark[], p: Point, slack: number): number {
  for (let i = marks.length - 1; i >= 0; i--) if (hitMark(marks[i], p, slack)) return i
  return -1
}

function mapMark(mark: Mark, map: (p: Point) => Point): Mark {
  switch (mark.kind) {
    case 'pen': return { ...mark, points: mark.points.map(map) }
    case 'step':
    case 'text': return { ...mark, at: map(mark.at) }
    case 'obscure':
      return {
        ...mark,
        area: mark.area.type === 'box' ? { ...mark.area, from: map(mark.area.from), to: map(mark.area.to) } : { ...mark.area, points: mark.area.points.map(map) },
      }
    default: return { ...mark, from: map(mark.from), to: map(mark.to) }
  }
}

export const moveMark = (mark: Mark, dx: number, dy: number): Mark => mapMark(mark, (p) => ({ x: p.x + dx, y: p.y + dy }))

/** The two ends a mark can be resized by; a drawn line, a number and a line of text are resized by their size. */
export function handlesOf(mark: Mark): [Point, Point] | null {
  if (mark.kind === 'obscure') return mark.area.type === 'box' ? [mark.area.from, mark.area.to] : null
  return mark.kind === 'arrow' || mark.kind === 'box' || mark.kind === 'circle' || mark.kind === 'marker' ? [mark.from, mark.to] : null
}

export function moveHandle(mark: Mark, end: 0 | 1, to: Point): Mark {
  const key = end === 0 ? 'from' : 'to'
  if (mark.kind === 'obscure') return mark.area.type === 'box' ? { ...mark, area: { ...mark.area, [key]: to } } : mark
  return handlesOf(mark) ? ({ ...mark, [key]: to } as Mark) : mark
}

/** Where a point of a w by h picture lands when the picture is turned. */
export function turnPoint(p: Point, turn: Turn, w: number, h: number): Point {
  if (turn === 'cw') return { x: h - p.y, y: p.x }
  if (turn === 'ccw') return { x: p.y, y: w - p.x }
  return turn === 'h' ? { x: w - p.x, y: p.y } : { x: p.x, y: h - p.y }
}

export function turnMark(mark: Mark, turn: Turn, w: number, h: number): Mark {
  // Words and numbers stay upright: their middle goes with the picture.
  if (mark.kind === 'text') {
    const size = textSize(mark.text, mark.size)
    const middle = turnPoint({ x: mark.at.x + size.width / 2, y: mark.at.y + size.height / 2 }, turn, w, h)
    return { ...mark, at: { x: middle.x - size.width / 2, y: middle.y - size.height / 2 } }
  }
  return mapMark(mark, (p) => turnPoint(p, turn, w, h))
}

export const nextStep = (marks: Mark[]) => marks.reduce((top, mark) => (mark.kind === 'step' ? Math.max(top, mark.n) : top), 0) + 1

/** Black on a light colour, white on a dark one: what a line of text is outlined with so it reads on any picture. */
export function outlineFor(color: string): string {
  const value = Number.parseInt(color.replace('#', '').padEnd(6, '0').slice(0, 6), 16)
  const r = (value >> 16) & 255
  const g = (value >> 8) & 255
  const b = value & 255
  return 0.299 * r + 0.587 * g + 0.114 * b > 140 ? '#000000' : '#ffffff'
}

/** The two barbs of an arrow's head, at the tip `to`, for a line from `from`. */
export function arrowHead(from: Point, to: Point, width: number): [Point, Point] {
  const angle = Math.atan2(to.y - from.y, to.x - from.x)
  const length = Math.max(width * 4.5, 18)
  const spread = Math.PI / 7
  return [
    { x: to.x - length * Math.cos(angle - spread), y: to.y - length * Math.sin(angle - spread) },
    { x: to.x - length * Math.cos(angle + spread), y: to.y - length * Math.sin(angle + spread) },
  ]
}

const sheet = (width: number, height: number) => {
  const canvas = document.createElement('canvas')
  canvas.width = Math.max(1, width)
  canvas.height = Math.max(1, height)
  return canvas
}

/** The shape of an area as a path on `ctx`, in picture pixels (translated by the caller). */
function traceArea(ctx: CanvasRenderingContext2D, area: Area) {
  if (area.type === 'box') {
    const box = boxOf(area.from, area.to)
    ctx.fillRect(box.x, box.y, box.width, box.height)
    return
  }
  ctx.lineCap = 'round'
  ctx.lineJoin = 'round'
  ctx.lineWidth = area.width
  if (area.points.length === 1) {
    ctx.beginPath()
    ctx.arc(area.points[0].x, area.points[0].y, area.width / 2, 0, Math.PI * 2)
    ctx.fill()
    return
  }
  ctx.beginPath()
  area.points.forEach((point, index) => (index === 0 ? ctx.moveTo(point.x, point.y) : ctx.lineTo(point.x, point.y)))
  ctx.stroke()
}

/** An effect over an area of the picture as painted so far: the area is cut out, given the effect, trimmed to the
 *  shape the pointer made, and laid back. */
function drawObscure(target: CanvasRenderingContext2D, source: HTMLCanvasElement, mark: Extract<Mark, { kind: 'obscure' }>) {
  const w = source.width
  const h = source.height
  const inner = areaBounds(mark.area, w, h)
  if (inner.width < 2 || inner.height < 2) return
  const strength = Math.max(1, mark.strength)
  const result = sheet(inner.width, inner.height)
  const rctx = result.getContext('2d')!
  if (mark.effect === 'solid') {
    rctx.fillStyle = mark.color
    rctx.fillRect(0, 0, result.width, result.height)
  } else if (mark.effect === 'mosaic') {
    const block = Math.max(2, Math.round(strength))
    const small = sheet(Math.ceil(inner.width / block), Math.ceil(inner.height / block))
    small.getContext('2d')!.drawImage(source, inner.x, inner.y, inner.width, inner.height, 0, 0, small.width, small.height)
    rctx.imageSmoothingEnabled = false
    rctx.drawImage(small, 0, 0, small.width, small.height, 0, 0, result.width, result.height)
  } else {
    // A blur needs what lies around the area, or its edges fade into nothing: blurred with a margin, then trimmed.
    const outer = areaBounds(mark.area, w, h, Math.ceil(strength * 3))
    const blurred = sheet(outer.width, outer.height)
    const bctx = blurred.getContext('2d')!
    bctx.filter = `blur(${strength}px)`
    bctx.drawImage(source, outer.x, outer.y, outer.width, outer.height, 0, 0, outer.width, outer.height)
    rctx.drawImage(blurred, inner.x - outer.x, inner.y - outer.y, inner.width, inner.height, 0, 0, inner.width, inner.height)
  }
  const mask = sheet(inner.width, inner.height)
  const mctx = mask.getContext('2d')!
  mctx.translate(-inner.x, -inner.y)
  mctx.fillStyle = '#ffffff'
  mctx.strokeStyle = '#ffffff'
  traceArea(mctx, mark.area)
  rctx.globalCompositeOperation = 'destination-in'
  rctx.drawImage(mask, 0, 0)
  target.drawImage(result, inner.x, inner.y)
}

/** One mark, in the picture's own pixels. */
export function drawMark(ctx: CanvasRenderingContext2D, mark: Mark) {
  if (mark.kind === 'obscure') return drawObscure(ctx, ctx.canvas, mark)
  ctx.save()
  ctx.lineCap = 'round'
  ctx.lineJoin = 'round'
  ctx.strokeStyle = mark.color
  ctx.fillStyle = mark.color
  if (mark.kind === 'pen') {
    ctx.lineWidth = mark.width
    ctx.beginPath()
    if (mark.points.length === 1) {
      ctx.arc(mark.points[0].x, mark.points[0].y, mark.width / 2, 0, Math.PI * 2)
      ctx.fill()
    } else {
      mark.points.forEach((point, index) => (index === 0 ? ctx.moveTo(point.x, point.y) : ctx.lineTo(point.x, point.y)))
      ctx.stroke()
    }
  } else if (mark.kind === 'arrow') {
    ctx.lineWidth = mark.width
    const [left, right] = arrowHead(mark.from, mark.to, mark.width)
    // The shaft stops inside the head, so its round end does not poke past the tip.
    ctx.beginPath()
    ctx.moveTo(mark.from.x, mark.from.y)
    ctx.lineTo((left.x + right.x) / 2, (left.y + right.y) / 2)
    ctx.stroke()
    ctx.beginPath()
    ctx.moveTo(mark.to.x, mark.to.y)
    ctx.lineTo(left.x, left.y)
    ctx.lineTo(right.x, right.y)
    ctx.closePath()
    ctx.fill()
  } else if (mark.kind === 'box') {
    const { x, y, width, height } = boxOf(mark.from, mark.to)
    ctx.lineWidth = mark.width
    ctx.lineJoin = 'miter'
    ctx.strokeRect(x, y, width, height)
  } else if (mark.kind === 'circle') {
    const { x, y, width, height } = boxOf(mark.from, mark.to)
    ctx.lineWidth = mark.width
    ctx.beginPath()
    ctx.ellipse(x + width / 2, y + height / 2, width / 2, height / 2, 0, 0, Math.PI * 2)
    ctx.stroke()
  } else if (mark.kind === 'marker') {
    const { x, y, width, height } = boxOf(mark.from, mark.to)
    ctx.globalAlpha = 0.38
    ctx.fillRect(x, y, width, height)
  } else if (mark.kind === 'step') {
    ctx.beginPath()
    ctx.arc(mark.at.x, mark.at.y, mark.size / 2, 0, Math.PI * 2)
    ctx.fill()
    ctx.fillStyle = outlineFor(mark.color)
    ctx.font = `700 ${mark.size * 0.6}px "JetBrains Mono", monospace`
    ctx.textAlign = 'center'
    ctx.textBaseline = 'middle'
    ctx.fillText(String(mark.n), mark.at.x, mark.at.y + mark.size * 0.03)
  } else if (mark.kind === 'text') {
    ctx.font = `700 ${mark.size}px "JetBrains Mono", monospace`
    ctx.textBaseline = 'top'
    ctx.lineWidth = Math.max(2, mark.size / 8)
    ctx.strokeStyle = outlineFor(mark.color)
    mark.text.split('\n').forEach((line, index) => {
      const y = mark.at.y + index * mark.size * 1.2
      ctx.strokeText(line, mark.at.x, y)
      ctx.fillText(line, mark.at.x, y)
    })
  }
  ctx.restore()
}

/** The picture turned and flipped, on its own canvas. */
export function turned(image: CanvasImageSource & { width: number; height: number }, turns: Turn[]): HTMLCanvasElement {
  let canvas = sheet(image.width, image.height)
  canvas.getContext('2d')!.drawImage(image, 0, 0)
  for (const turn of turns) {
    const quarter = turn === 'cw' || turn === 'ccw'
    const next = sheet(quarter ? canvas.height : canvas.width, quarter ? canvas.width : canvas.height)
    const ctx = next.getContext('2d')!
    // The same mapping the marks take, as a matrix.
    const origin = turnPoint({ x: 0, y: 0 }, turn, canvas.width, canvas.height)
    const right = turnPoint({ x: 1, y: 0 }, turn, canvas.width, canvas.height)
    const down = turnPoint({ x: 0, y: 1 }, turn, canvas.width, canvas.height)
    ctx.setTransform(right.x - origin.x, right.y - origin.y, down.x - origin.x, down.y - origin.y, origin.x, origin.y)
    ctx.drawImage(canvas, 0, 0)
    canvas = next
  }
  return canvas
}

/** Paints the turned picture and its marks onto `canvas`. */
export function paint(canvas: HTMLCanvasElement, picture: HTMLCanvasElement, marks: Mark[]) {
  if (canvas.width !== picture.width) canvas.width = picture.width
  if (canvas.height !== picture.height) canvas.height = picture.height
  const ctx = canvas.getContext('2d')!
  ctx.clearRect(0, 0, canvas.width, canvas.height)
  ctx.drawImage(picture, 0, 0)
  for (const mark of marks) drawMark(ctx, mark)
}
