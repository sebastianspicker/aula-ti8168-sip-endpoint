import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { PollingLifecycle } from './pollingLifecycle'

describe('PollingLifecycle', () => {
  const doc = Object.assign(new EventTarget(), { hidden: false })
  beforeEach(() => { vi.stubGlobal('document', doc) })
  afterEach(() => { doc.hidden = false; vi.unstubAllGlobals() })

  it('drops the result of a read that was in flight when the page was hidden', async () => {
    let resolve: (value: string) => void = () => undefined
    const load = vi.fn(() => new Promise<string>(done => { resolve = done }))
    const success = vi.fn()
    const lifecycle = new PollingLifecycle({ load, success, failure: vi.fn() }, 1000)
    lifecycle.start()
    expect(load).toHaveBeenCalledTimes(1)
    doc.hidden = true
    doc.dispatchEvent(new Event('visibilitychange'))
    resolve('stale')
    await Promise.resolve()
    expect(success).not.toHaveBeenCalled()
    lifecycle.stop()
  })

  it('resolves refresh only after a read that started after the call', async () => {
    const reads: Array<(value: string) => void> = []
    const success = vi.fn()
    const lifecycle = new PollingLifecycle({ load: () => new Promise<string>(done => { reads.push(done) }), success, failure: vi.fn() }, 1000)
    lifecycle.start()
    let resolved = false
    void lifecycle.refresh().then(() => { resolved = true })
    reads[0]('before the action')
    await new Promise(resolve => setTimeout(resolve))
    expect(reads).toHaveLength(2)
    expect(resolved).toBe(false)
    reads[1]('after the action')
    await new Promise(resolve => setTimeout(resolve))
    expect(resolved).toBe(true)
    expect(success).toHaveBeenLastCalledWith('after the action')
    lifecycle.stop()
  })

  it('releases a waiting refresh when the page is hidden or the lifecycle stops', async () => {
    for (const interrupt of ['hide', 'stop']) {
      const lifecycle = new PollingLifecycle({ load: () => new Promise<string>(() => undefined), success: vi.fn(), failure: vi.fn() }, 1000)
      lifecycle.start()
      const waiting = lifecycle.refresh()
      if (interrupt === 'stop') lifecycle.stop()
      else { doc.hidden = true; doc.dispatchEvent(new Event('visibilitychange')) }
      await expect(waiting).resolves.toBeUndefined()
      doc.hidden = false
      lifecycle.stop()
    }
  })
})
