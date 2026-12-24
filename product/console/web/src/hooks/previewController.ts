export type PreviewPlayerState = 'idle' | 'loading' | 'playing' | 'paused' | 'ended' | 'unsupported' | 'in use' | 'unavailable'

export type PreviewPlayer = {
  on: (event: string, listener: (...args: any[]) => void) => void
  off: (event: string, listener: (...args: any[]) => void) => void
  attachMediaElement: (element: HTMLMediaElement) => void
  detachMediaElement: () => void
  load: () => void
  play: () => Promise<void> | void
  pause: () => void
  unload: () => void
  destroy: () => void
}

/** Resolves to null when the browser cannot play the stream. `refused` is true
 * when the gateway did not accept the last request's token. */
export type CreatePreviewPlayer = (refused: boolean) => Promise<{
  player: PreviewPlayer
  events: { ERROR: string; LOADING_COMPLETE: string }
} | null>

const RESTART_AFTER_END_MS = 1_000
const FIRST_RETRY_MS = 2_000
const MAX_RETRY_MS = 30_000

export class PreviewController {
  private stopped = false
  private hidden = document.hidden
  // Every teardown starts a new generation; callbacks of older players are ignored.
  private generation = 0
  private release: (() => void) | null = null
  private timer: ReturnType<typeof setTimeout> | undefined
  private retryMs = FIRST_RETRY_MS
  private refused = false

  constructor(
    private create: CreatePreviewPlayer,
    private element: HTMLMediaElement,
    private changed: (state: PreviewPlayerState) => void
  ) {}

  start() {
    document.addEventListener('visibilitychange', this.visibilityChanged)
    if (!this.hidden) void this.connect()
  }

  stop() {
    this.stopped = true
    document.removeEventListener('visibilitychange', this.visibilityChanged)
    this.teardown()
  }

  private async connect() {
    const generation = ++this.generation
    const current = () => generation === this.generation
    this.changed('loading')
    try {
      const created = await this.create(this.refused)
      if (!current()) {
        created?.player.destroy()
        return
      }
      if (created === null) {
        this.changed('unsupported')
        return
      }
      this.refused = false
      const { player, events } = created
      const onError = (_type?: unknown, _detail?: unknown, info?: { code?: number }) => {
        if (current()) this.failed(info?.code)
      }
      let played = false
      const onEnd = () => {
        if (!current()) return
        // A stream that ends at once would otherwise be requested every second for ever.
        if (!played) return this.failed()
        this.teardown()
        this.changed('ended')
        this.reconnect(RESTART_AFTER_END_MS)
      }
      const onPlaying = () => {
        played = true
        this.retryMs = FIRST_RETRY_MS
        this.changed('playing')
      }
      this.element.addEventListener('playing', onPlaying)
      this.release = () => {
        this.element.removeEventListener('playing', onPlaying)
        player.off(events.ERROR, onError)
        player.off(events.LOADING_COMPLETE, onEnd)
        player.pause()
        player.unload()
        player.detachMediaElement()
        player.destroy()
      }
      player.on(events.ERROR, onError)
      player.on(events.LOADING_COMPLETE, onEnd)
      player.attachMediaElement(this.element)
      player.load()
      // Autoplay can be blocked, or paused before the first frame. The video's own control starts it then.
      Promise.resolve(player.play()).catch(() => { if (current() && !played) this.changed('paused') })
    } catch {
      if (current()) this.failed()
    }
  }

  private failed(status?: number) {
    this.teardown()
    if (status === 403) this.refused = true
    this.changed(status === 409 ? 'in use' : 'unavailable')
    this.reconnect(this.retryMs)
    this.retryMs = Math.min(this.retryMs * 2, MAX_RETRY_MS)
  }

  private reconnect(delayMs: number) {
    this.timer = setTimeout(() => { void this.connect() }, delayMs)
  }

  private teardown() {
    this.generation += 1
    clearTimeout(this.timer)
    const release = this.release
    this.release = null
    release?.()
  }

  private visibilityChanged = () => {
    if (this.stopped || document.hidden === this.hidden) return
    this.hidden = document.hidden
    if (this.hidden) {
      this.teardown()
      this.changed('idle')
    } else void this.connect()
  }
}
