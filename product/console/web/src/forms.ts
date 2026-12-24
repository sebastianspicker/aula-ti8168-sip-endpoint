import { readText, roleFromApi, type JsonRecord, type Role } from './types'

// Letters of most scripts.
const NAME_CHARACTERS = /^[\x20-\x7e\u00c0-\u1fff\u2c00-\ud7ff]*$/
// Characters between them that show nothing, a blank or only change others. The gateway has the same list.
const INVISIBLE_CHARACTERS = new RegExp(
  '[\\u034f\\u0600-\\u0605\\u061c\\u06dd\\u070f\\u0890-\\u0891\\u08e2\\u115f-\\u1160\\u1680' +
    '\\u17b4-\\u17b5\\u180b-\\u180f\\u3000\\u3164]',
)

/** The rule of gateway_safe_reference_name in the gateway, which counts bytes. */
export function directoryNameProblem(name: string): string | null {
  if (name === '') return 'Enter a name.'
  if (new TextEncoder().encode(name).length > 64)
    return 'Use at most 64 characters. Letters with accents count as two or three.'
  if (!NAME_CHARACTERS.test(name) || INVISIBLE_CHARACTERS.test(name) || /[/@%\\]/.test(name))
    return 'Use letters, digits and common punctuation, but not / @ % or \\.'
  return /sip:/i.test(name) ? 'The name must not contain "sip:".' : null
}

export const SIP_PASSWORD_RULE = '12 to 256 ASCII characters, without quotes or backslashes.'

/** The rule of aula_control_decode_credentials in the daemon. */
export function sipPasswordProblem(password: string): string | null {
  if (password.length < 12) return 'Use at least 12 characters.'
  if (password.length > 256) return 'Use at most 256 characters.'
  return /[^\x20-\x7e]|["\\]/.test(password) ? 'Use only ASCII characters, without quotes or backslashes.' : null
}

/** A role of null means that none was chosen: an existing account keeps its own. */
export function accountTarget(draft: { username: string; role: Role | null }, accounts: JsonRecord[]) {
  const existing = accounts.find(entry => readText(entry, 'username') === draft.username)
  return { exists: existing !== undefined, role: draft.role ?? roleFromApi(existing?.role) ?? 'viewer' }
}
