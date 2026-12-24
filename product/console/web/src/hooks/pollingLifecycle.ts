type PollingCallbacks<T> = {
  load: (signal: AbortSignal) => Promise<T>
  success: (data: T) => void
  failure: (error: unknown) => void
}

type PendingRead = { controller: AbortController }

type FollowUp = { promise: Promise<void>; resolve: () => void }

function followUp(): FollowUp {
  let resolve: () => void = () => undefined
  const promise = new Promise<void>(done => { resolve = done })
  return { promise, resolve }
}

export class PollingLifecycle<T> {
  private stopped = false
  private hidden = document.hidden
  private pending: FollowUp | null = null
  private active: PendingRead | null = null
  private timer: ReturnType<typeof setTimeout> | undefined

  constructor(private callbacks: PollingCallbacks<T>, private intervalMs: number) {}

  start() {
    document.addEventListener('visibilitychange', this.visibilityChanged)
    void this.refresh()
  }

  stop() {
    this.stopped = true
    document.removeEventListener('visibilitychange', this.visibilityChanged)
    this.cancelRead()
  }

  refresh = (): Promise<void> => {
    if (this.stopped || this.hidden) return Promise.resolve()
    // The running read may predate the caller's action, so wait for the next one.
    if (this.active) return (this.pending ??= followUp()).promise
    clearTimeout(this.timer)
    const read: PendingRead = { controller: new AbortController() }
    this.active = read
    return this.run(read)
  }

  private async run(read: PendingRead) {
    try {
      const data = await this.callbacks.load(read.controller.signal)
      if (this.active === read) this.callbacks.success(data)
    } catch (error) {
      if (this.active === read && !read.controller.signal.aborted) this.callbacks.failure(error)
    } finally {
      if (this.active === read) {
        // A rejected aggregate loader may still have sibling requests running.
        read.controller.abort()
        this.finish()
      }
    }
  }

  private finish() {
    this.active = null
    const pending = this.pending
    if (pending) {
      this.pending = null
      void this.refresh().then(pending.resolve)
    } else {
      this.timer = setTimeout(() => { void this.refresh() }, this.intervalMs)
    }
  }

  private cancelRead() {
    clearTimeout(this.timer)
    const read = this.active
    this.active = null
    this.pending?.resolve()
    this.pending = null
    read?.controller.abort()
  }

  private visibilityChanged = () => {
    if (document.hidden === this.hidden) return
    this.hidden = document.hidden
    if (this.hidden) this.cancelRead()
    else void this.refresh()
  }
}
