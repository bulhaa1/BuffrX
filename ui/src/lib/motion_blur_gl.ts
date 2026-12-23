// The preview's motion blur: the steps of the engine's (src/engine/motion_blur.h) with the same numbers, as WebGL
// passes. Motion is found on a picture 320 wide, each pixel is smeared along its own motion, and what stays put over a
// moving picture is left sharp. Frames are never mixed.

export const BLOCK = 4
const WIDTH = 320
const COARSE = 7
const TILE = 8
const STILL = 8
const PROOF = 20
const REPEATS = 3

/** What the search read back for each block: x, y (pixels of the small picture), fate (1 changed and unexplained,
 *  2 changed and matched) and the block's changed pixels. Out: the vectors in pixels of the frame, four numbers each. */
export function settleMotion(found: Float32Array, wide: number, high: number, small: { width: number; height: number }, scale: { x: number; y: number }) {
  let changed = 0
  let lost = 0
  let matched = 0
  for (let i = 0; i < wide * high; i++) {
    changed += found[i * 4 + 3]
    if (found[i * 4 + 2] === 1) lost++
    else if (found[i * 4 + 2] === 2) matched++
  }
  const repeated = changed <= Math.floor((small.width * small.height) / 4000)
  const vectors = new Float32Array(wide * high * 4)
  // After a cut nearly every block is unexplained: the whole frame stays sharp.
  if (matched * 4 < lost + matched) return { repeated, vectors }
  const xs = new Array<number>(9)
  const ys = new Array<number>(9)
  for (let y = 0; y < high; y++) {
    for (let x = 0; x < wide; x++) {
      let n = 0
      for (let j = -1; j <= 1; j++) {
        for (let i = -1; i <= 1; i++, n++) {
          const at = (Math.min(high - 1, Math.max(0, y + j)) * wide + Math.min(wide - 1, Math.max(0, x + i))) * 4
          xs[n] = found[at]
          ys[n] = found[at + 1]
        }
      }
      xs.sort((a, b) => a - b)
      ys.sort((a, b) => a - b)
      vectors[(y * wide + x) * 4] = xs[4] * scale.x
      vectors[(y * wide + x) * 4 + 1] = ys[4] * scale.y
    }
  }
  return { repeated, vectors }
}

const HEAD = `#version 300 es
precision highp float;
precision highp int;
precision highp sampler2D;
out vec4 color;
`
// Rows of every texture run as the picture's do, so a pass reads and writes the same pixel.
const VERTEX = `#version 300 es
void main() {
  vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}`
const AT = `
ivec2 held(sampler2D t, ivec2 p) { return clamp(p, ivec2(0), textureSize(t, 0) - 1); }
`
const SHRINK = `${HEAD}${AT}
uniform sampler2D from;
uniform ivec2 to;
uniform bool rgb;
float read(ivec2 p) {
  vec3 c = texelFetch(from, p, 0).rgb;
  return rgb ? dot(c, vec3(0.2126, 0.7152, 0.0722)) : c.r;
}
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy), size = textureSize(from, 0);
  ivec2 low = p * size / to, high = max(low + 1, (p + 1) * size / to);
  int skip = high.x - low.x >= 4 ? 2 : 1;
  float sum = 0.0, count = 0.0;
  for (int y = low.y; y < high.y; y += skip)
    for (int x = low.x; x < high.x; x += skip) { sum += read(ivec2(x, y)); count += 1.0; }
  color = vec4(sum / count);
}`
// The search's loop bounds are uniforms: constants would be unrolled, and Direct3D then takes half a second to compile.
const WINDOW = `${AT}
uniform sampler2D now, before;
uniform int side, reach;
float window(ivec2 corner, ivec2 by) {
  float sum = 0.0;
  for (int j = 0; j < side; j++)
    for (int i = 0; i < side; i++) {
      ivec2 p = corner + ivec2(i, j);
      sum += abs(texelFetch(now, held(now, p), 0).r - texelFetch(before, held(before, p - by), 0).r);
    }
  return sum * 255.0 / 64.0;
}
`
const COARSE_SEARCH = `${HEAD}${WINDOW}
void main() {
  ivec2 block = ivec2(gl_FragCoord.xy), best = ivec2(0);
  float least = 1e9;
  for (int dy = -reach; dy <= reach; dy++)
    for (int dx = -reach; dx <= reach; dx++) {
      float cost = window(block * 2 - 3, ivec2(dx, dy)) + 0.1 * float(abs(dx) + abs(dy));
      if (cost < least) { least = cost; best = ivec2(dx, dy); }
    }
  color = vec4(vec2(best), 0.0, 0.0);
}`
const REFINE = `${HEAD}${WINDOW}
uniform sampler2D coarse;
float part(float a, float b, float c) {
  float bend = a - 2.0 * b + c;
  return bend > 0.0 ? clamp(0.5 * (a - c) / bend, -0.5, 0.5) : 0.0;
}
void main() {
  ivec2 block = ivec2(gl_FragCoord.xy), corner = block * ${BLOCK} - 2;
  ivec2 guess = ivec2(texelFetch(coarse, block, 0).xy) * 2, best = ivec2(0);
  float still = window(corner, ivec2(0)), least = still, match = still;
  for (int dy = -2; dy <= 2; dy++)
    for (int dx = -2; dx <= 2; dx++) {
      ivec2 d = guess + ivec2(dx, dy);
      float difference = window(corner, d), cost = difference + 0.05 * float(abs(d.x) + abs(d.y));
      if (cost < least) { least = cost; match = difference; best = d; }
    }
  float changed = 0.0;
  for (int y = 0; y < ${BLOCK}; y++)
    for (int x = 0; x < ${BLOCK}; x++) {
      ivec2 p = held(now, block * ${BLOCK} + ivec2(x, y));
      changed += abs(texelFetch(now, p, 0).r - texelFetch(before, p, 0).r) * 255.0 > 6.5 ? 1.0 : 0.0;
    }
  float fate = still > 8.0 ? 1.0 : 0.0;
  if (match > 18.0 || match > still * 0.7) { color = vec4(0.0, 0.0, fate, changed); return; }
  vec2 v = vec2(best) + vec2(
    part(window(corner, best - ivec2(1, 0)), match, window(corner, best + ivec2(1, 0))),
    part(window(corner, best - ivec2(0, 1)), match, window(corner, best + ivec2(0, 1))));
  color = vec4(v, fate * 2.0, changed);
}`
// Pixels of the frame, and whether one stayed as it was (with a pair of near neighbours, so a chance match is not enough).
const STAYED = `${AT}
uniform sampler2D now, before;
float luma(sampler2D t, ivec2 p) { return dot(texelFetch(t, held(t, p), 0).rgb, vec3(0.2126, 0.7152, 0.0722)) * 255.0; }
bool same(ivec2 p) { return abs(luma(now, p) - luma(before, p)) <= ${STILL}.5; }
bool stayed(ivec2 p) {
  return same(p) && ((same(p - ivec2(0, 2)) && same(p + ivec2(0, 2))) || (same(p - ivec2(2, 0)) && same(p + ivec2(2, 0))));
}
`
// The motion at a tile's middle, between the block vectors around it.
const MOTION = `
uniform sampler2D vectors;
uniform vec2 blockSize;
vec2 motionAt(ivec2 tile) {
  vec2 middle = (vec2(tile) + 0.5) * ${TILE}.0;
  return texture(vectors, middle / (blockSize * vec2(textureSize(vectors, 0)))).xy;
}
`
const PROVE = `${HEAD}${STAYED}${MOTION}
void main() {
  ivec2 tile = ivec2(gl_FragCoord.xy), size = textureSize(now, 0);
  ivec2 v = ivec2(round(motionAt(tile)));
  int proof = 0;
  if (v != ivec2(0))
    for (int y = tile.y * ${TILE}; y < min(size.y, (tile.y + 1) * ${TILE}); y++)
      for (int x = tile.x * ${TILE}; x < min(size.x, (tile.x + 1) * ${TILE}); x++) {
        ivec2 p = ivec2(x, y);
        if (stayed(p) && abs(luma(now, p) - luma(before, p - v)) > ${PROOF}.0) proof++;
      }
  color = vec4(proof >= 8 ? 1.0 : 0.0);
}`
const MASK = `${HEAD}${STAYED}
uniform sampler2D proven;
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy), tile = p / ${TILE};
  bool keep = false;
  for (int j = -1; j <= 1; j++)
    for (int i = -1; i <= 1; i++) keep = keep || texelFetch(proven, held(proven, tile + ivec2(i, j)), 0).r > 0.5;
  color = vec4(keep && stayed(p) ? 1.0 : 0.0);
}`
const COPY = `${HEAD}
uniform sampler2D from;
uniform ivec2 to;
void main() { color = texture(from, gl_FragCoord.xy / vec2(to)); }`
const SMEAR = `${HEAD}${AT}
uniform sampler2D frame, fixedMask;
uniform float shutter, longest;
${MOTION}
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  vec4 here = texelFetch(frame, p, 0);
  vec2 along = motionAt(p / ${TILE}) * shutter;
  float size = length(along);
  if (size > longest) { along *= longest / size; size = longest; }
  if (size < 1.5 || texelFetch(fixedMask, p, 0).r > 0.5) { color = here; return; }
  int taps = size < 6.0 ? 4 : size < 14.0 ? 8 : 16;
  vec3 sum = vec3(0.0);
  float count = 0.0;
  for (int k = 0; k < taps; k++) {
    ivec2 q = held(frame, p + ivec2(round(along * ((float(k) + 0.5) / float(taps) - 0.5))));
    if (texelFetch(fixedMask, q, 0).r > 0.5) continue;
    sum += texelFetch(frame, q, 0).rgb;
    count += 1.0;
  }
  color = count > 0.0 ? vec4(sum / count, 1.0) : here;
}`

export interface PreviewBlur {
  /** Takes the frame now on the player, to be shown at most width by height. `fresh` after a seek: there is nothing
   *  to compare it with. `gap` is how many of the video's own frames lie since the frame before: the player may
   *  skip some. */
  frame: (video: HTMLVideoElement, width: number, height: number, fresh: boolean, gap: number) => void
  /** The texture to draw: the newest frame, smeared by `shutter` (the share of one frame's motion; 0 copies and
   *  costs nothing more than the upload). Null before the first frame. */
  picture: (shutter: number) => WebGLTexture | null
  /** There is nothing to tell the newest frame's motion from: it is the only one, or the one before is the same. */
  lone: () => boolean
  /** Draws the held frames at another size from the next picture on. */
  size: (width: number, height: number) => void
  /** Gives the lone frame the one before it, read elsewhere while the player is paused. */
  before: (video: HTMLVideoElement) => void
  dispose: () => void
}

/** A GPU that cannot render to float textures gets the frames as they are, unblurred. */
export function previewBlur(gl: WebGL2RenderingContext): PreviewBlur {
  const able = !!gl.getExtension('EXT_color_buffer_float')
  const programs: WebGLProgram[] = []
  const program = (source: string) => {
    const made = gl.createProgram()!
    for (const [type, text] of [[gl.VERTEX_SHADER, VERTEX], [gl.FRAGMENT_SHADER, source]] as const) {
      const shader = gl.createShader(type)!
      gl.shaderSource(shader, text)
      gl.compileShader(shader)
      gl.attachShader(made, shader)
      gl.deleteShader(shader)
    }
    gl.linkProgram(made)
    if (!gl.getProgramParameter(made, gl.LINK_STATUS)) console.error(`motion blur shader: ${gl.getProgramInfoLog(made)}`)
    gl.useProgram(made)
    gl.uniform1i(gl.getUniformLocation(made, 'side'), 8)
    gl.uniform1i(gl.getUniformLocation(made, 'reach'), COARSE)
    programs.push(made)
    return made
  }
  // Compiled at the first use of blur, so a colour change alone does not wait for the search shaders.
  const build = () => ({ shrink: program(SHRINK), coarse: program(COARSE_SEARCH), refine: program(REFINE), prove: program(PROVE), mask: program(MASK), copy: program(COPY), smear: program(SMEAR) })
  let shaders: ReturnType<typeof build> | null = null
  const target = gl.createFramebuffer()
  const UNIT = 2 // units 0 and 1 are the look's picture and table

  interface Surface { texture: WebGLTexture; width: number; height: number; internal: number }
  const surfaces: Surface[] = []
  const surface = (internal: number, linear = false): Surface => {
    const texture = gl.createTexture()!
    gl.activeTexture(gl.TEXTURE0 + UNIT)
    gl.bindTexture(gl.TEXTURE_2D, texture)
    const filter = linear ? gl.LINEAR : gl.NEAREST
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, filter)
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, filter)
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE)
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE)
    const made = { texture, width: 0, height: 0, internal }
    surfaces.push(made)
    return made
  }
  const size = (of: Surface, width: number, height: number) => {
    if (of.width === width && of.height === height) return
    of.width = width
    of.height = height
    gl.activeTexture(gl.TEXTURE0 + UNIT)
    gl.bindTexture(gl.TEXTURE_2D, of.texture)
    const [format, type] = of.internal === gl.R8 ? [gl.RED, gl.UNSIGNED_BYTE] : of.internal === gl.RGBA16F ? [gl.RGBA, gl.FLOAT] : [gl.RGBA, gl.UNSIGNED_BYTE]
    gl.texImage2D(gl.TEXTURE_2D, 0, of.internal, width, height, 0, format, type, null)
  }

  // The player's last two frames as it gave them, so blur switched on while paused has a pair to work from.
  const raw = [surface(gl.RGBA8, true), surface(gl.RGBA8, true)]
  // At the preview's size, three of each: the newest, the one before it, and a spare the next frame lands in.
  const full = [surface(gl.RGBA8, true), surface(gl.RGBA8, true), surface(gl.RGBA8, true)]
  const small = [surface(gl.R8), surface(gl.R8), surface(gl.R8)]
  const halves = [surface(gl.R8), surface(gl.R8)]
  const rough = surface(gl.RGBA16F)
  const fine = surface(gl.RGBA16F)
  const motion = surface(gl.RGBA16F, true)
  const proven = surface(gl.R8)
  const fixed = surface(gl.R8)
  const out = surface(gl.RGBA8, true)

  let at = 0
  let held = 0
  let shown = { width: 0, height: 0 }
  let since = 1
  let active = false
  let current = 0
  let previous = 1
  let spare = 2
  let frames = 0
  let repeats = 0
  let moving = false
  let step = 1

  const draw = (using: WebGLProgram, into: Surface, inputs: Record<string, Surface>, values: Record<string, number[]> = {}) => {
    gl.useProgram(using)
    Object.entries(inputs).forEach(([name, from], i) => {
      gl.activeTexture(gl.TEXTURE0 + UNIT + i)
      gl.bindTexture(gl.TEXTURE_2D, from.texture)
      gl.uniform1i(gl.getUniformLocation(using, name), UNIT + i)
    })
    for (const [name, value] of Object.entries(values)) {
      const location = gl.getUniformLocation(using, name)
      if (name === 'to') gl.uniform2i(location, value[0], value[1])
      else if (name === 'rgb') gl.uniform1i(location, value[0])
      else if (value.length === 2) gl.uniform2f(location, value[0], value[1])
      else gl.uniform1f(location, value[0])
    }
    gl.bindFramebuffer(gl.FRAMEBUFFER, target)
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, into.texture, 0)
    gl.viewport(0, 0, into.width, into.height)
    gl.drawArrays(gl.TRIANGLES, 0, 3)
    gl.bindFramebuffer(gl.FRAMEBUFFER, null)
  }

  const forget = () => {
    frames = 0
    moving = false
  }

  // One frame through the motion search.
  const take = (source: Surface, gap: number) => {
    const { shrink, coarse, refine, copy } = shaders!
    const { width, height } = shown
    const into = full[spare]
    size(into, width, height)
    draw(copy, into, { from: source }, { to: [width, height] })
    const sw = Math.min(WIDTH, width)
    const sh = Math.max(1, Math.round((height * sw) / width))
    size(small[spare], sw, sh)
    draw(shrink, small[spare], { from: into }, { to: [sw, sh], rgb: [1] })
    if (!frames) {
      ;[current, spare] = [spare, current]
      frames = 1
      repeats = 0
      moving = false
      return
    }
    const hw = Math.max(1, sw >> 1)
    const hh = Math.max(1, sh >> 1)
    const wide = Math.max(1, Math.floor(sw / BLOCK))
    const high = Math.max(1, Math.floor(sh / BLOCK))
    size(halves[0], hw, hh)
    size(halves[1], hw, hh)
    draw(shrink, halves[0], { from: small[spare] }, { to: [hw, hh], rgb: [0] })
    draw(shrink, halves[1], { from: small[current] }, { to: [hw, hh], rgb: [0] })
    size(rough, wide, high)
    size(fine, wide, high)
    draw(coarse, rough, { now: halves[0], before: halves[1] })
    draw(refine, fine, { now: small[spare], before: small[current], coarse: rough })
    // shortcut: a blocking read of one small texture per frame; a pixel-buffer fence if the preview ever stutters.
    const found = new Float32Array(wide * high * 4)
    gl.bindFramebuffer(gl.FRAMEBUFFER, target)
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, fine.texture, 0)
    gl.readPixels(0, 0, wide, high, gl.RGBA, gl.FLOAT, found)
    gl.bindFramebuffer(gl.FRAMEBUFFER, null)
    const settled = settleMotion(found, wide, high, { width: sw, height: sh }, { x: width / sw, y: height / sh })
    if (settled.repeated) {
      // A game slower than the capture repeats frames: the same motion holds, for a short while.
      if (++repeats > REPEATS) moving = false
      return
    }
    ;[previous, current, spare] = [current, spare, previous]
    frames = 2
    repeats = 0
    moving = true
    // The motion since the last frame seen is brought down to one frame's.
    step = 1 / Math.max(1, gap)
    size(motion, wide, high)
    gl.activeTexture(gl.TEXTURE0 + UNIT)
    gl.bindTexture(gl.TEXTURE_2D, motion.texture)
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, wide, high, gl.RGBA, gl.FLOAT, settled.vectors)
  }

  const put = (into: Surface, video: HTMLVideoElement) => {
    into.width = video.videoWidth
    into.height = video.videoHeight
    gl.activeTexture(gl.TEXTURE0 + UNIT)
    gl.bindTexture(gl.TEXTURE_2D, into.texture)
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, video)
  }

  return {
    size(width, height) {
      shown = { width, height }
      active = false
    },
    lone: () => able && (held === 1 || (active && !moving)),
    before(video) {
      if (held !== 1 && moving) return
      put(raw[at ^ 1], video)
      held = 2
      since = 1
      active = false // the pair is taken again at the next picture
    },
    frame(video, width, height, fresh, gap) {
      const last = raw[at]
      if (fresh || last.width !== video.videoWidth || last.height !== video.videoHeight) {
        held = 0
        forget()
      }
      at ^= 1
      const into = raw[at]
      put(into, video)
      held = Math.min(2, held + 1)
      shown = { width, height }
      since = gap
      if (active) take(into, gap)
    },
    picture(shutter) {
      if (!held) return null
      if (!able || shutter <= 0) {
        active = false
        return raw[at].texture
      }
      if (!active) {
        shaders ??= build()
        active = true
        forget()
        if (held === 2) take(raw[at ^ 1], 1)
        take(raw[at], since)
      }
      if (!moving) return raw[at].texture
      const newest = full[current]
      const { width, height } = newest
      const blockSize = [(width * BLOCK) / small[current].width, (height * BLOCK) / small[current].height]
      size(proven, Math.ceil(width / TILE), Math.ceil(height / TILE))
      size(fixed, width, height)
      size(out, width, height)
      const pair = { now: newest, before: full[previous] }
      draw(shaders!.prove, proven, { ...pair, vectors: motion }, { blockSize })
      draw(shaders!.mask, fixed, { ...pair, proven })
      draw(shaders!.smear, out, { frame: newest, fixedMask: fixed, vectors: motion },
        { blockSize, shutter: [shutter * step], longest: [(96 * width) / 2560] })
      return out.texture
    },
    dispose() {
      for (const each of surfaces) gl.deleteTexture(each.texture)
      for (const each of programs) gl.deleteProgram(each)
      gl.deleteFramebuffer(target)
    },
  }
}
