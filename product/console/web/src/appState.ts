import type { ApiError, Page, Role } from './types'

export type View = { legacy: boolean; page: Page }

export const homeView = ({ legacy }: { legacy: boolean; page?: Page }): View => ({ legacy, page: legacy ? 'calls' : 'room' })

/** Other hashes, such as the skip link target, are not routes and change nothing. */
export function routeForHash(hash: string): View | null {
  return hash === '' || hash === '#legacy' ? homeView({ legacy: hash === '#legacy' }) : null
}

/** A 401 just means that nobody is signed in yet. */
export const initialSessionError = (cause: unknown): ApiError | null =>
  (cause as ApiError)?.status === 401 ? null : cause as ApiError

/** Leaves the console only when the session is gone; otherwise returns why it is not. */
export async function signOut(logout: () => Promise<void>, leave: () => void): Promise<ApiError | null> {
  try {
    await logout()
  } catch (cause) {
    const error = cause as ApiError
    if (error.status !== 401) return { code: 'SIGN_OUT_FAILED', message: `You are still signed in. ${error.message}`, status: error.status }
  }
  leave()
  return null
}

type SignInClient = {
  bootstrap: (username: string, password: string, code: string) => Promise<unknown>
  login: (username: string, password: string) => Promise<{ data: { role: Role } }>
}

export async function signIn(client: SignInClient, mode: 'login' | 'bootstrap', username: string, password: string,
  code: string, bootstrapped: () => void): Promise<Role> {
  if (mode === 'bootstrap') {
    await client.bootstrap(username, password, code)
    bootstrapped()
  }
  return (await client.login(username, password)).data.role
}
