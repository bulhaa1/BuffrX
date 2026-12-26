/** A file as the shell's own scheme serves it. WebView2 knows a scheme as `http://<scheme>.localhost`, WebKitGTK as `<scheme>://localhost`. */
export function schemeUrl(scheme: 'media' | 'thumbnails', name: string): string {
  const webkit = typeof navigator !== 'undefined' && /Linux/.test(navigator.userAgent)
  return `${webkit ? `${scheme}://localhost/` : `http://${scheme}.localhost/`}${encodeURIComponent(name)}`
}
