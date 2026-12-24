import { describe, expect, it, vi } from 'vitest'
import { homeView, initialSessionError, routeForHash, signIn, signOut } from './appState'

describe('routeForHash', () => {
  it('knows the legacy view and the empty hash only', () => {
    expect(routeForHash('#legacy')).toEqual({ legacy: true, page: 'calls' })
    expect(routeForHash('')).toEqual({ legacy: false, page: 'room' })
    expect(routeForHash('#main-content')).toBeNull()
    expect(routeForHash('#other')).toBeNull()
  })
})

describe('homeView', () => {
  it('leaves the page of the previous session and keeps the view', () => {
    expect(homeView({ legacy: true, page: 'settings' })).toEqual({ legacy: true, page: 'calls' })
    expect(homeView({ legacy: false, page: 'settings' })).toEqual({ legacy: false, page: 'room' })
  })
})

describe('signOut', () => {
  const error = (status: number) => ({ code: 'X', message: 'x', status })

  it('leaves after success or 401', async () => {
    for (const logout of [() => Promise.resolve(), () => Promise.reject(error(401))]) {
      const leave = vi.fn()
      await expect(signOut(logout, leave)).resolves.toBeNull()
      expect(leave).toHaveBeenCalledTimes(1)
    }
  })

  it('stays and says so after any other failure', async () => {
    const leave = vi.fn()
    await expect(signOut(() => Promise.reject(error(503)), leave)).resolves.toEqual({
      code: 'SIGN_OUT_FAILED', message: 'You are still signed in. x', status: 503
    })
    expect(leave).not.toHaveBeenCalled()
  })
})

describe('initialSessionError', () => {
  it('shows every failure except a missing session', () => {
    const offline = { code: 'NETWORK_UNAVAILABLE', message: 'offline', status: 0 }
    expect(initialSessionError(offline)).toBe(offline)
    expect(initialSessionError({ code: 'UNAUTHORIZED', message: 'x', status: 401 })).toBeNull()
  })
})

describe('signIn', () => {
  it('switches to sign-in when bootstrap worked and the login failed', async () => {
    const client = {
      bootstrap: vi.fn(async () => undefined),
      login: vi.fn(async () => { throw { status: 503 } })
    }
    const bootstrapped = vi.fn()
    await expect(signIn(client, 'bootstrap', 'a', 'b', 'c', bootstrapped)).rejects.toEqual({ status: 503 })
    expect(bootstrapped).toHaveBeenCalledTimes(1)
  })

  it('stays in setup when bootstrap fails, and does not bootstrap on sign-in', async () => {
    const client = {
      bootstrap: vi.fn(async () => { throw { status: 403 } }),
      login: vi.fn(async () => ({ data: { role: 'admin' as const } }))
    }
    const bootstrapped = vi.fn()
    await expect(signIn(client, 'bootstrap', 'a', 'b', 'c', bootstrapped)).rejects.toEqual({ status: 403 })
    expect(bootstrapped).not.toHaveBeenCalled()
    await expect(signIn(client, 'login', 'a', 'b', '', bootstrapped)).resolves.toBe('admin')
    expect(client.bootstrap).toHaveBeenCalledTimes(1)
  })
})
