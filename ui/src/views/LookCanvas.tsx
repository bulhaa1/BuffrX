// The preview of a clip's colour and effects: the player's own frames drawn again through the same colour table the
// export is given, with motion blur, sharpen and vignette worked the way the engine's export works them. A frame is
// drawn when the player presents one or a setting changes; at rest nothing runs.

import { useEffect, useRef, useState } from 'react'
import { buildLut, LUT_SIZE, sharpenAmount, vignetteAngle, type Look } from '../lib/look'
import { previewBlur } from '../lib/motion_blur_gl'

const VERTEX = `#version 300 es
out vec2 uv;
void main() {
  vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  uv = vec2(p.x, 1.0 - p.y);
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}`
const FRAGMENT = `#version 300 es
precision highp float;
precision highp sampler3D;
in vec2 uv;
out vec4 color;
uniform sampler2D picture;
uniform sampler3D lut;
uniform vec2 size;
uniform vec4 crop;
uniform float sharp, angle;
void main() {
  vec3 c = texture(picture, uv).rgb;
  if (sharp > 0.0) {
    vec2 d = 1.5 / size;
    vec3 around = texture(picture, uv + vec2(d.x, 0.0)).rgb + texture(picture, uv - vec2(d.x, 0.0)).rgb +
                  texture(picture, uv + vec2(0.0, d.y)).rgb + texture(picture, uv - vec2(0.0, d.y)).rgb;
    c = clamp(c + sharp * (c - around * 0.25), 0.0, 1.0);
  }
  c = texture(lut, c * ${(LUT_SIZE - 1) / LUT_SIZE} + ${0.5 / LUT_SIZE}).rgb;
  if (angle > 0.0) {
    float far = length((uv - crop.xy - crop.zw * 0.5) * size) / length(crop.zw * 0.5 * size);
    c *= far > 1.0 ? 0.0 : pow(cos(angle * far), 4.0);
  }
  color = vec4(c, 1.0);
}`

interface Renderer {
  frame: (video: HTMLVideoElement, moved: boolean, gap: number) => void
  draw: (look: Look, crop: [number, number, number, number], speed: number) => void
  lone: () => boolean
  before: (video: HTMLVideoElement) => void
  size: (video: HTMLVideoElement, full: boolean) => void
  dispose: () => void
}

function renderer(canvas: HTMLCanvasElement): Renderer | null {
  const gl = canvas.getContext('webgl2', { preserveDrawingBuffer: true, antialias: false, alpha: false })
  if (!gl) return null
  const program = gl.createProgram()!
  for (const [type, source] of [[gl.VERTEX_SHADER, VERTEX], [gl.FRAGMENT_SHADER, FRAGMENT]] as const) {
    const shader = gl.createShader(type)!
    gl.shaderSource(shader, source)
    gl.compileShader(shader)
    gl.attachShader(program, shader)
  }
  gl.linkProgram(program)
  if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
    console.error(gl.getProgramInfoLog(program))
    return null
  }
  gl.useProgram(program)
  const uniform = (name: string) => gl.getUniformLocation(program, name)
  const texture = (unit: number, target: number) => {
    const made = gl.createTexture()
    gl.activeTexture(gl.TEXTURE0 + unit)
    gl.bindTexture(target, made)
    gl.texParameteri(target, gl.TEXTURE_MIN_FILTER, gl.LINEAR)
    gl.texParameteri(target, gl.TEXTURE_MAG_FILTER, gl.LINEAR)
    for (const wrap of [gl.TEXTURE_WRAP_S, gl.TEXTURE_WRAP_T, gl.TEXTURE_WRAP_R]) gl.texParameteri(target, wrap, gl.CLAMP_TO_EDGE)
    return made
  }
  const table = texture(1, gl.TEXTURE_3D)
  gl.uniform1i(uniform('picture'), 0)
  gl.uniform1i(uniform('lut'), 1)
  gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1)
  const blur = previewBlur(gl)
  let filled = false
  let made: Look | null = null

  const fit = (video: HTMLVideoElement, widest: number) => {
    const k = Math.min(1, widest / video.videoWidth)
    const width = Math.round(video.videoWidth * k)
    const height = Math.round(video.videoHeight * k)
    if (canvas.width !== width || canvas.height !== height) {
      canvas.width = width
      canvas.height = height
    }
    return { width, height }
  }

  return {
    lone: blur.lone,
    before: blur.before,
    // The preview is drawn at 1920 wide at most; a saved frame is drawn again at the video's own size.
    size(video, full) {
      const { width, height } = fit(video, full ? video.videoWidth : 1920)
      blur.size(width, height)
    },
    frame(video, moved, gap) {
      const { width, height } = fit(video, 1920)
      blur.frame(video, width, height, moved, gap)
      filled = true
    },
    draw(look, crop, speed) {
      if (!filled) return
      // A sped-up clip moves further between the frames the export keeps.
      const source = blur.picture((look.blur / 100) * Math.max(1, speed))
      gl.useProgram(program)
      gl.viewport(0, 0, canvas.width, canvas.height)
      gl.activeTexture(gl.TEXTURE0)
      gl.bindTexture(gl.TEXTURE_2D, source)
      gl.activeTexture(gl.TEXTURE1)
      gl.bindTexture(gl.TEXTURE_3D, table)
      if (made !== look) {
        made = look
        gl.texImage3D(gl.TEXTURE_3D, 0, gl.RGB8, LUT_SIZE, LUT_SIZE, LUT_SIZE, 0, gl.RGB, gl.UNSIGNED_BYTE, buildLut(look))
      }
      gl.uniform2f(uniform('size'), canvas.width, canvas.height)
      gl.uniform4f(uniform('crop'), ...crop)
      gl.uniform1f(uniform('sharp'), sharpenAmount(look.sharp))
      gl.uniform1f(uniform('angle'), vignetteAngle(look.vig))
      gl.drawArrays(gl.TRIANGLES, 0, 3)
    },
    dispose() {
      blur.dispose()
      gl.deleteTexture(table)
      gl.deleteProgram(program)
    },
  }
}

/** Drawn over its player. `crop` is the kept frame as shares of the picture: the vignette belongs to it. */
export function LookCanvas({ video, fps, look, crop, speed, className }: {
  video: React.RefObject<HTMLVideoElement | null>
  /** The video's own frame rate, for the blur; 0 when unknown. */
  fps: number
  look: Look
  crop: [number, number, number, number]
  speed: number
  className?: string
}) {
  const canvas = useRef<HTMLCanvasElement>(null)
  const [restored, setRestored] = useState(0)
  const state = useRef<{ r: Renderer | null; fps: number; look: Look; crop: [number, number, number, number]; speed: number; settle?: () => void }>({ r: null, fps, look, crop, speed })
  state.current.fps = fps
  state.current.look = look
  state.current.crop = crop
  state.current.speed = speed

  useEffect(() => {
    const element = video.current
    const target = canvas.current
    if (!element || !target) return
    const lost = (event: Event) => event.preventDefault()
    const onRestored = () => setRestored((n) => n + 1)
    target.addEventListener('webglcontextlost', lost)
    target.addEventListener('webglcontextrestored', onRestored)
    const r = renderer(target)
    state.current.r = r
    if (!r) {
      return () => {
        target.removeEventListener('webglcontextlost', lost)
        target.removeEventListener('webglcontextrestored', onRestored)
      }
    }
    let handle = 0
    let last = -1
    // Paused with blur on and one frame only (just opened, just sought): a second, hidden player reads the frame
    // before, so the real one never moves.
    let second: HTMLVideoElement | null = null
    const release = () => {
      if (!second) return
      second.onseeked = null
      second.removeAttribute('src')
      second.load()
      second = null
    }
    const frameTime = () => 1 / (state.current.fps || 60)
    const settle = () => {
      if (!element.paused || state.current.look.blur <= 0) return release()
      // The first frame of a file has nothing before it, here as in the export.
      if (!r.lone() || last < frameTime() * 0.75) return
      if (!second) {
        second = document.createElement('video')
        second.muted = true
        second.preload = 'auto'
        second.crossOrigin = 'anonymous'
      }
      if (second.getAttribute('src') !== element.currentSrc) second.src = element.currentSrc
      let back = 0.75
      second.onseeked = () => {
        if (!second || second.seeking || !element.paused) return
        r.before(second)
        r.draw(state.current.look, state.current.crop, state.current.speed)
        // A paused time can sit late in its frame, and the step back then read that same frame: go a little further.
        if (back < 1.25 && r.lone()) second.currentTime = last - frameTime() * (back += 0.5)
      }
      second.currentTime = last - frameTime() * back
    }
    state.current.settle = settle
    const show = (time: number) => {
      if (element.readyState < 2 || !element.videoWidth) return
      // The same frame presented again is not a second one.
      if (last < 0 || Math.abs(time - last) >= frameTime() / 2) {
        // Paused, only the next frame pairs with this one: two seeks are not neighbours.
        const far = element.paused ? frameTime() * 1.5 : 0.25
        r.frame(element, last < 0 || time < last || time - last > far, Math.round((time - last) * state.current.fps))
        last = time
      }
      r.draw(state.current.look, state.current.crop, state.current.speed)
      settle()
    }
    // Sent around a frame being saved; dispatching is synchronous, so the canvas is ready when it returns.
    const resize = (full: boolean) => {
      if (!element.videoWidth) return
      r.size(element, full)
      r.draw(state.current.look, state.current.crop, state.current.speed)
    }
    const still = () => resize(true)
    const live = () => resize(false)
    target.addEventListener('still', still)
    target.addEventListener('live', live)
    element.addEventListener('play', release)
    const presented = (_: number, frame: VideoFrameCallbackMetadata) => {
      show(frame.mediaTime)
      handle = element.requestVideoFrameCallback(presented)
    }
    handle = element.requestVideoFrameCallback(presented)
    // A frame already on screen before this canvas existed presents nothing new.
    show(element.currentTime)
    return () => {
      target.removeEventListener('webglcontextlost', lost)
      target.removeEventListener('webglcontextrestored', onRestored)
      element.cancelVideoFrameCallback(handle)
      element.removeEventListener('play', release)
      target.removeEventListener('still', still)
      target.removeEventListener('live', live)
      release()
      state.current.settle = undefined
      r.dispose()
      state.current.r = null
    }
  }, [video, restored])

  useEffect(() => {
    state.current.r?.draw(look, crop, speed)
    state.current.settle?.()
  }, [look, crop[0], crop[1], crop[2], crop[3], speed]) // eslint-disable-line react-hooks/exhaustive-deps -- the four numbers are the crop

  return <canvas ref={canvas} data-look className={className} />
}
