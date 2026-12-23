// Builds the editor's colour lookup tables and expected colour-patch values for editor-golden.ps1.
// Run with: node --experimental-strip-types tools/editor-golden-lut.mjs <request.json> <output.json>

import { readFileSync, writeFileSync } from 'node:fs'
import { base64Url, buildLut, colorOf, hasColor } from '../ui/src/lib/look.ts'

const args = process.argv.slice(2)
if (args.length !== 2) {
  console.error('usage: node --experimental-strip-types tools/editor-golden-lut.mjs <request.json> <output.json>')
  process.exit(2)
}

const request = JSON.parse(readFileSync(args[0], 'utf8'))
const patches = Array.isArray(request.patches) ? request.patches : []

const describe = (look) => {
  const lut = base64Url(buildLut(look))
  const expected = patches.map(([r, g, b]) =>
    colorOf(look, r / 255, g / 255, b / 255).map((value) => Math.max(0, Math.min(255, Math.round(value * 255)))),
  )
  return { look, hasColor: hasColor(look), lut, expected }
}

const looks = {}
for (const [name, look] of Object.entries(request.looks ?? {})) looks[name] = describe(look)

writeFileSync(args[1], JSON.stringify({ looks }, null, 2))
