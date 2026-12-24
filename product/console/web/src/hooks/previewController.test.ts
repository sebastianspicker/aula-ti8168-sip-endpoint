import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { PreviewController, type PreviewPlayer, type PreviewPlayerState } from './previewController'

const EVENTS = { ERROR: 'error', LOADING_COMPLETE: 'loading_complete' }

function fakePlayer(element: EventTarget = new EventTarget()) {
  const listeners = new Map<string, (...args: unknown[]) => void>()
  let refuse: (cause: Error) => void = () => undefined
  const player = {
    on: vi.fn((event: string, listener: (...args: unknown[]) => void) => { listeners.set(event, listener) }),
    off: vi.fn((event: string) => { listeners.delete(event) }),
    attachMediaElement: vi.fn(), detachMediaElement: vi.fn(), load: vi.fn(), pause: vi.fn(), unload: vi.fn(),
    destroy: vi.fn(),
    play: vi.fn(() => new Promise<void>((_, reject) => { refuse = reject }))
  }
  return {
    player: player satisfies PreviewPlayer,
    emit: (event: string, ...args: unknown[]) => listeners.get(event)?.(...args),
    firstFrame: () => { element.dispatchEvent(new Event('playing')) },
    refusePlay: async () => { refuse(new Error('NotAllowedError')); await vi.advanceTimersByTimeAsync(0) }
  }
}

function fail(current: ReturnType<typeof fakePlayer>, code: number) {
  current.emit(EVENTS.ERROR, 'NetworkError', 'HttpStatusCodeInvalid', { code })
}

describe('PreviewController', () => {
  const doc = Object.assign(new EventTarget(), { hidden: false })
  const show = (hidden: boolean) => { doc.hidden = hidden; doc.dispatchEvent(new Event('visibilitychange')) }
  beforeEach(() => { vi.useFakeTimers(); vi.stubGlobal('document', doc) })
  afterEach(() => { doc.hidden = false; vi.useRealTimers(); vi.unstubAllGlobals() })

  async function start() {
    const players: Array<ReturnType<typeof fakePlayer>> = []
    const states: PreviewPlayerState[] = []
    const element = new EventTarget()
    const create = vi.fn(async (_refused: boolean) => {
      players.push(fakePlayer(element))
      return { player: players[players.length - 1].player, events: EVENTS }
    })
    const controller = new PreviewController(create, element as HTMLMediaElement, state => { states.push(state) })
    controller.start()
    await vi.advanceTimersByTimeAsync(0)
    return { controller, create, players, latest: () => players[players.length - 1], state: () => states[states.length - 1] }
  }

  it('replaces the player one second after the stream ended', async () => {
    const preview = await start()
    preview.latest().firstFrame()
    expect(preview.state()).toBe('playing')
    preview.latest().emit(EVENTS.LOADING_COMPLETE)
    expect(preview.state()).toBe('ended')
    expect(preview.players[0].player.destroy).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(999)
    expect(preview.players).toHaveLength(1)
    await vi.advanceTimersByTimeAsync(1)
    expect(preview.players).toHaveLength(2)
    preview.controller.stop()
  })

  it('retries after an error, doubling to 30 s until a frame plays', async () => {
    const preview = await start()
    for (const delay of [2000, 4000, 8000, 16000, 30000, 30000]) {
      const count = preview.players.length
      fail(preview.latest(), 503)
      expect(preview.state()).toBe('unavailable')
      await vi.advanceTimersByTimeAsync(delay - 1)
      expect(preview.players).toHaveLength(count)
      await vi.advanceTimersByTimeAsync(1)
      expect(preview.players).toHaveLength(count + 1)
    }
    preview.latest().firstFrame()
    fail(preview.latest(), 503)
    const count = preview.players.length
    await vi.advanceTimersByTimeAsync(2000)
    expect(preview.players).toHaveLength(count + 1)
    preview.controller.stop()
  })

  it('waits longer each time when streams end before anything played', async () => {
    const preview = await start()
    for (const delay of [2000, 4000, 8000]) {
      const count = preview.players.length
      preview.latest().emit(EVENTS.LOADING_COMPLETE)
      expect(preview.state()).toBe('unavailable')
      await vi.advanceTimersByTimeAsync(delay - 1)
      expect(preview.players).toHaveLength(count)
      await vi.advanceTimersByTimeAsync(1)
      expect(preview.players).toHaveLength(count + 1)
    }
    preview.controller.stop()
  })

  it('says that the preview is in use after HTTP 409', async () => {
    const preview = await start()
    fail(preview.latest(), 409)
    expect(preview.state()).toBe('in use')
    preview.controller.stop()
  })

  it('retries when the player cannot be created', async () => {
    const create = vi.fn(async (): Promise<null> => { throw new Error('chunk load failed') })
    const controller = new PreviewController(create, new EventTarget() as HTMLMediaElement, () => undefined)
    controller.start()
    await vi.advanceTimersByTimeAsync(2000)
    expect(create).toHaveBeenCalledTimes(2)
    controller.stop()
  })

  it('keeps the player when the browser does not start it by itself', async () => {
    const preview = await start()
    await preview.latest().refusePlay()
    expect(preview.state()).toBe('paused')
    await vi.advanceTimersByTimeAsync(60_000)
    expect(preview.players).toHaveLength(1)
    preview.latest().firstFrame()
    expect(preview.state()).toBe('playing')
    preview.controller.stop()
    expect(preview.latest().player.destroy).toHaveBeenCalledTimes(1)
  })

  it('asks for a new session after HTTP 403, until a player was created', async () => {
    const preview = await start()
    fail(preview.latest(), 403)
    preview.create.mockRejectedValueOnce(new Error('network'))
    await vi.advanceTimersByTimeAsync(2000)
    await vi.advanceTimersByTimeAsync(4000)
    fail(preview.latest(), 503)
    await vi.advanceTimersByTimeAsync(8000)
    expect(preview.create.mock.calls.map(([refused]) => refused)).toEqual([false, true, true, false])
    preview.controller.stop()
  })

  it('reports an unsupported browser once', async () => {
    const create = vi.fn(async () => null)
    const changed = vi.fn()
    const controller = new PreviewController(create, new EventTarget() as HTMLMediaElement, changed)
    controller.start()
    await vi.advanceTimersByTimeAsync(60_000)
    expect(changed).toHaveBeenLastCalledWith('unsupported')
    expect(create).toHaveBeenCalledTimes(1)
    controller.stop()
  })

  it('releases the player while the tab is hidden', async () => {
    const preview = await start()
    show(true)
    expect(preview.players[0].player.destroy).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(60_000)
    expect(preview.players).toHaveLength(1)
    show(false)
    await vi.advanceTimersByTimeAsync(0)
    expect(preview.players).toHaveLength(2)
    preview.controller.stop()
  })

  it('creates no player in a tab that starts hidden', async () => {
    doc.hidden = true
    const preview = await start()
    expect(preview.create).not.toHaveBeenCalled()
    preview.controller.stop()
  })

  it('stops every timer and destroys the player on stop', async () => {
    const preview = await start()
    fail(preview.latest(), 503)
    preview.controller.stop()
    expect(vi.getTimerCount()).toBe(0)
    const running = await start()
    running.controller.stop()
    expect(running.players[0].player.destroy).toHaveBeenCalledTimes(1)
    show(true)
    show(false)
    await vi.advanceTimersByTimeAsync(60_000)
    expect(running.players).toHaveLength(1)
  })

  it('discards a player that arrives after stop without attaching it', async () => {
    const late = fakePlayer()
    let resolve: (value: { player: PreviewPlayer; events: typeof EVENTS }) => void = () => undefined
    const controller = new PreviewController(() => new Promise(done => { resolve = done }), new EventTarget() as HTMLMediaElement, () => undefined)
    controller.start()
    controller.stop()
    resolve({ player: late.player, events: EVENTS })
    await vi.advanceTimersByTimeAsync(0)
    expect(late.player.attachMediaElement).not.toHaveBeenCalled()
    expect(late.player.destroy).toHaveBeenCalledTimes(1)
  })
})
