import { describe, expect, it, vi } from 'vitest'
import { ToneQueue } from './toneQueue'

function controlled() {
  const calls: Array<{ tone: string; resolve: () => void; reject: (error: unknown) => void }> = []
  const send = vi.fn((tone: string) => new Promise<void>((resolve, reject) => { calls.push({ tone, resolve, reject }) }))
  const sent = vi.fn()
  const failed = vi.fn()
  return { calls, sent, failed, queue: new ToneQueue(send, sent, failed) }
}
const settle = () => new Promise(resolve => setTimeout(resolve))

describe('ToneQueue', () => {
  it('sends quick presses one after another in order', async () => {
    const { calls, sent, queue } = controlled()
    for (const tone of ['1', '2', '3']) queue.push(tone)
    for (let index = 0; index < 3; index += 1) {
      expect(calls).toHaveLength(index + 1)
      calls[index].resolve()
      await settle()
    }
    expect(sent.mock.calls.map(([tone]) => tone)).toEqual(['1', '2', '3'])
  })

  it('drops the waiting tones after a failure and works again afterwards', async () => {
    const { calls, failed, queue } = controlled()
    queue.push('1'); queue.push('2')
    calls[0].reject('refused')
    await settle()
    expect(failed).toHaveBeenCalledWith('refused')
    expect(calls).toHaveLength(1)
    queue.push('3')
    expect(calls[1].tone).toBe('3')
  })

  it('drops the waiting tones when cleared', async () => {
    const { calls, queue } = controlled()
    queue.push('1'); queue.push('2')
    queue.clear()
    calls[0].resolve()
    await settle()
    expect(calls).toHaveLength(1)
  })
})
