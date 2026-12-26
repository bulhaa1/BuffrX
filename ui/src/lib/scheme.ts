/** A file as the shell serves it. WebView2 knows a scheme as `http://<scheme>.localhost`, WebKitGTK as `<scheme>://localhost`.
 *  WebKitGTK plays no video from a scheme, so there the shell names a server of its own for files (loopback.rs). */
export function schemeUrl(scheme: 'media' | 'thumbnails', name: string): string {
  const files = (globalThis as { __BUFFRX_FILES?: string }).__BUFFRX_FILES
  if (scheme === 'media' && files) return files + encodeURIComponent(name)
  const webkit = typeof navigator !== 'undefined' && /Linux/.test(navigator.userAgent)
  return `${webkit ? `${scheme}://localhost/` : `http://${scheme}.localhost/`}${encodeURIComponent(name)}`
}
