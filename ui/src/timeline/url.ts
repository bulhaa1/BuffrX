import { schemeUrl } from '../lib/scheme.ts'

// The packaged host serves media through its own scheme (lib/scheme.ts); the dev server
// (`tools/dev-bridge.mjs`) serves the same paths under `/media/` and cannot answer that host.
const dev = Boolean((window as unknown as { __buffrxDevBridge?: boolean }).__buffrxDevBridge)

/** A file the engine named, as a URL a `<img>`, a `<video>` or a fetch can reach. */
export const mediaUrl = (path: string) =>
  dev ? `/media/${encodeURIComponent(path)}` : schemeUrl('media', path)
