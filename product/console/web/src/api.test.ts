import { afterEach, describe, expect, it, vi } from 'vitest'
import { ConsoleApi } from './api'

function reply(status: number, body: unknown): Response {
  return new Response(JSON.stringify(body), { status, headers: { 'content-type': 'application/json' } })
}

function stubFetch(response: Response) {
  vi.stubGlobal('fetch', vi.fn<typeof globalThis.fetch>().mockResolvedValueOnce(response))
}

afterEach(() => {
  vi.unstubAllGlobals()
})

describe('ConsoleApi session end', () => {
  it('reports an ended session when an authenticated read gets 401', async () => {
    stubFetch(reply(401, { revision: 1, ok: false, error: { code: 'SESSION_EXPIRED', message: 'session expired' } }))
    const api = new ConsoleApi()
    const ended = vi.fn()
    api.onSessionEnded = ended
    await expect(api.status()).rejects.toMatchObject({ code: 'SESSION_EXPIRED', status: 401 })
    expect(ended).toHaveBeenCalledTimes(1)
  })

  it('does not report a session end for a rejected login', async () => {
    stubFetch(reply(401, { revision: 1, ok: false, error: { code: 'AUTH_INVALID', message: 'invalid credentials' } }))
    const api = new ConsoleApi()
    const ended = vi.fn()
    api.onSessionEnded = ended
    await expect(api.login('admin', 'not-the-password')).rejects.toMatchObject({ code: 'AUTH_INVALID', status: 401 })
    expect(ended).not.toHaveBeenCalled()
  })
})

describe('ConsoleApi CSRF recovery', () => {
  const invalid = () => reply(403, { revision: 1, ok: false, error: { code: 'CSRF_INVALID', message: 'CSRF token is invalid' } })
  const session = (csrf_token: string) => reply(200, { revision: 1, ok: true, data: { role: 1, csrf_token } })

  it('refreshes the session once and reports the error without repeating the action', async () => {
    const fetch = vi.fn<typeof globalThis.fetch>().mockResolvedValueOnce(invalid()).mockResolvedValueOnce(session('new-token'))
    vi.stubGlobal('fetch', fetch)
    const api = new ConsoleApi()
    const refreshed = vi.fn()
    api.onSessionRefreshed = refreshed
    await expect(api.hangup()).rejects.toEqual({
      code: 'CSRF_INVALID', status: 403, message: 'CSRF token is invalid. The session was refreshed, try again.'
    })
    expect(fetch).toHaveBeenCalledTimes(2)
    expect(fetch.mock.calls[1][0]).toBe('/zoom/api/v1/auth/session')
    expect(refreshed).toHaveBeenCalledWith('viewer')
    expect(api.previewStreamHeaders()).toEqual({ 'X-CSRF-Token': 'new-token' })
  })

  it('reports the original error when the refresh fails', async () => {
    const fetch = vi.fn<typeof globalThis.fetch>().mockResolvedValueOnce(invalid()).mockRejectedValueOnce(new TypeError('offline'))
    vi.stubGlobal('fetch', fetch)
    await expect(new ConsoleApi().hangup()).rejects.toMatchObject({ code: 'CSRF_INVALID', message: 'CSRF token is invalid' })
    expect(fetch).toHaveBeenCalledTimes(2)
  })
})
