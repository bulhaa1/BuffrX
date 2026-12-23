import assert from 'node:assert/strict'
import { test } from 'node:test'
import { fetchChunkBytes, fetchFinalizedChunkBytes } from './chunk-fetch.ts'

const PIECE = 10
/** The media scheme: pieces of ten bytes, and how many requests were open at once. */
const serve = (file, stats = { open: 0, most: 0, asked: [] }) => [async (address, options) => {
  const from = Number(new URL(address, 'http://media.localhost').searchParams.get('piece'))
  stats.asked.push(from)
  stats.most = Math.max(stats.most, ++stats.open)
  await new Promise((resolve) => setTimeout(resolve, 3 + (from * 7) % 5))
  stats.open--
  if (options?.signal?.aborted) throw Object.assign(new Error('aborted'), { name: 'AbortError' })
  const bytes = file.bytes
  if (from >= bytes.length) return new Response(null, { status: 416 })
  const end = Math.min(from + PIECE, bytes.length)
  return new Response(bytes.slice(from, end), { status: 206, headers: { 'Content-Range': `bytes ${from}-${end - 1}/${bytes.length}` } })
}, stats]
const count = (n) => Uint8Array.from({ length: n }, (_, i) => i)

test('a complete single piece is returned without copying its buffer', async () => {
  const bytes = count(5)
  const response = {
    status: 206,
    headers: new Headers({ 'Content-Range': 'bytes 20-24/25' }),
    arrayBuffer: async () => bytes.buffer,
  }
  const got = await fetchChunkBytes('http://media.localhost/a', undefined, async () => response, 20)
  assert.equal(got.buffer, bytes.buffer)
  assert.deepEqual(got, bytes)
})

test('a chunk larger than one piece is read a few pieces at a time and joined in order', async () => {
  for (const size of [1, 10, 11, 47, 95]) {
    const [fetch, stats] = serve({ bytes: count(size) })
    assert.deepEqual(await fetchChunkBytes('http://media.localhost/a', undefined, fetch), count(size))
    assert.equal(stats.asked.length, Math.ceil(size / PIECE), 'every piece once')
    assert.ok(stats.most <= 4 && (size < 47 || stats.most === 4), `${stats.most} at once for ${size} bytes`)
  }
})

test('finalized reads copy each batch before asking for the next batch', async () => {
  const file = count(65)
  const firstPiece = file.slice(0, PIECE)
  const fetch = async (url) => {
    const offset = Number(new URL(url).searchParams.get('piece'))
    if (offset === 50) firstPiece.fill(255)
    const bytes = offset === 0 ? firstPiece : file.slice(offset, offset + PIECE)
    return {
      status: 206,
      headers: new Headers({ 'Content-Range': `bytes ${offset}-${offset + bytes.length - 1}/${file.length}` }),
      arrayBuffer: async () => bytes.buffer,
    }
  }
  assert.deepEqual(await fetchChunkBytes('http://media.localhost/a', undefined, fetch, 0, 'finalized'), file)
})

test('a finalized read keeps its prefix if a later response reports a different file size', async () => {
  const initial = count(33)
  const extended = count(58)
  const [first] = serve({ bytes: initial })
  const [later] = serve({ bytes: extended })
  const got = await fetchChunkBytes('http://media.localhost/a', undefined, (url, options) =>
    (url.endsWith('piece=5') ? first : later)(url, options), 5, 'finalized')
  assert.deepEqual(got, extended.slice(5))
})

test('a file read from the middle, or growing while it is read, has no hole and no repeat', async () => {
  const [fromMiddle] = serve({ bytes: count(60) })
  assert.deepEqual(await fetchChunkBytes('http://media.localhost/a?x=1', undefined, fromMiddle, 25), count(60).slice(25))
  const file = { bytes: count(33) }
  const [growing] = serve(file)
  const read = fetchChunkBytes('http://media.localhost/a', undefined, growing)
  setTimeout(() => { file.bytes = count(58) }, 9)
  const got = await read
  assert.ok(got.length >= 33)
  assert.deepEqual(got, count(58).slice(0, got.length))
})

test('a piece that fails fails the read', async () => {
  const [fetch] = serve({ bytes: count(50) })
  await assert.rejects(fetchChunkBytes('http://media.localhost/a', undefined, (url, options) =>
    url.includes('piece=30') ? Promise.resolve(new Response(null, { status: 404 })) : fetch(url, options)), /404/)
})

test('a finalized read that fails is tried once more, and an abandoned one is not', async () => {
  const real = globalThis.fetch
  const [good] = serve({ bytes: count(20) })
  let calls = 0
  globalThis.fetch = (url, options) => (calls++ === 0 ? Promise.resolve(new Response(null, { status: 500 })) : good(url, options))
  try {
    assert.deepEqual(await fetchFinalizedChunkBytes('http://media.localhost/a', new AbortController().signal), count(20))
    calls = 0
    globalThis.fetch = () => (calls++, Promise.resolve(new Response(null, { status: 500 })))
    await assert.rejects(fetchFinalizedChunkBytes('http://media.localhost/a', new AbortController().signal), /500/)
    assert.equal(calls, 2)
    calls = 0
    const abandoned = new AbortController()
    const read = fetchFinalizedChunkBytes('http://media.localhost/a', abandoned.signal)
    setTimeout(() => abandoned.abort(), 20)
    await assert.rejects(read, { name: 'AbortError' })
    assert.equal(calls, 1)
  } finally {
    globalThis.fetch = real
  }
})
