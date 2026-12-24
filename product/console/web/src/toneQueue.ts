/** Sends keypad tones one at a time, in the order they were pressed. */
export class ToneQueue {
  private waiting: string[] = []
  private sending = false

  constructor(
    private send: (tone: string) => Promise<unknown>,
    private sent: (tone: string) => void,
    private failed: (error: unknown) => void
  ) {}

  push(tone: string) {
    this.waiting.push(tone)
    if (!this.sending) void this.drain()
  }

  clear() {
    this.waiting = []
  }

  private async drain() {
    this.sending = true
    for (let tone = this.waiting.shift(); tone !== undefined; tone = this.waiting.shift()) {
      try {
        await this.send(tone)
        this.sent(tone)
      } catch (error) {
        this.clear()
        this.failed(error)
      }
    }
    this.sending = false
  }
}
