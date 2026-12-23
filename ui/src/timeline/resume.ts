// Where the person was when the Timeline closed, so Alt+4 twice does not throw a review away.
// Only a review is kept: somebody at Live or at the newest footage wants the newest footage next time,
// and after a few minutes the old place is stale.

export interface Span {
  fromMs: number
  toMs: number
}
export interface Place {
  session: string
  at: number
  view: Span
  selection?: { inMs: number; outMs: number }
  savedAt: number
}

export const RESUME_WITHIN_MS = 5 * 60_000
/** Closer to the newest footage than this is "at the newest": the page's own opening moment serves it. */
export const NEWEST_MS = 30_000

export const placeToKeep = (place: Omit<Place, 'savedAt'>, newestMs: number, live: boolean, now: number): string =>
  live || (!place.selection && newestMs - place.at < NEWEST_MS) ? '' : JSON.stringify({ ...place, savedAt: now })

const fresh = (kept: string | null, now: number): Place | undefined => {
  try {
    const place = JSON.parse(kept || '') as Place
    return now - place.savedAt >= 0 && now - place.savedAt < RESUME_WITHIN_MS ? place : undefined
  } catch {
    return undefined
  }
}

/**
 * The session to open when none was asked for: the one a kept place is in. Empty when there is no such place, its session is
 * gone, or a recording has started since: that one is what the person came for. `startedAt` is in seconds.
 */
export const sessionToRestore = (kept: string | null, sessions: { id: string; startedAt?: number }[], current: string, now: number): string => {
  const place = fresh(kept, now)
  if (!place || !sessions.some((entry) => entry.id === place.session)) return ''
  const writing = sessions.find((entry) => entry.id === current)
  return current && current !== place.session && !((writing?.startedAt ?? Infinity) * 1000 <= place.savedAt) ? '' : place.session
}

/** The kept place, when it is for this session, recent, and its footage still exists. */
export const placeToRestore = (kept: string | null, session: string, loMs: number, hiMs: number, now: number): Place | undefined => {
  const place = fresh(kept, now)
  if (place?.session !== session) return undefined
  if (!(place.at >= loMs && place.at <= hiMs && place.view?.toMs > place.view?.fromMs)) return undefined
  const { selection } = place
  if (selection && !(selection.inMs >= loMs && selection.outMs <= hiMs && selection.outMs > selection.inMs)) delete place.selection
  return place
}
