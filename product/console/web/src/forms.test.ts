import { describe, expect, it } from 'vitest'
import { accountTarget, directoryNameProblem, sipPasswordProblem } from './forms'

describe('directoryNameProblem', () => {
  it('accepts what the gateway accepts', () => {
    for (const name of ['Board meeting', 'Room 1: main (SIP)', 'Hörsaal Ü1', 'Łódź', '会議', 'a'.repeat(64), 'ü'.repeat(32)]) expect(directoryNameProblem(name)).toBeNull()
  })

  it('explains what the gateway refuses', () => {
    for (const name of ['Tab\there', 'a/b', 'a@b', '100%', 'a\\b', 'next\u0085line', 'right\u202eleft', 'zero\u200bwidth', 'mark\u061c', '\u3164', 'a\u3000b', '😀'])
      expect(directoryNameProblem(name)).toMatch(/but not/)
    expect(directoryNameProblem('ü'.repeat(33))).toMatch(/64/)
    for (const name of ['SIP: lab', 'see sip:room']) expect(directoryNameProblem(name)).toMatch(/sip:/)
    expect(directoryNameProblem('a'.repeat(65))).toMatch(/64/)
    expect(directoryNameProblem('')).not.toBeNull()
  })
})

describe('sipPasswordProblem', () => {
  it('applies the daemon rule', () => {
    expect(sipPasswordProblem('correct horse !#~')).toBeNull()
    expect(sipPasswordProblem('a'.repeat(256))).toBeNull()
    expect(sipPasswordProblem('a'.repeat(11))).toMatch(/12/)
    expect(sipPasswordProblem('a'.repeat(257))).toMatch(/256/)
    for (const password of ['quote"quote1', 'back\\slash12', 'umlaut-ü-1234', 'tab\there-12345'])
      expect(sipPasswordProblem(password)).toMatch(/ASCII/)
  })
})

describe('accountTarget', () => {
  const accounts = [{ username: 'admin', role: 'admin' }]

  it('takes over the role of an existing account', () => {
    expect(accountTarget({ username: 'admin', role: null }, accounts)).toEqual({ exists: true, role: 'admin' })
  })

  it('starts a new account as viewer and keeps a chosen role', () => {
    expect(accountTarget({ username: 'admin2', role: null }, accounts)).toEqual({ exists: false, role: 'viewer' })
    expect(accountTarget({ username: 'new', role: 'operator' }, accounts)).toEqual({ exists: false, role: 'operator' })
    expect(accountTarget({ username: 'admin', role: 'viewer' }, accounts)).toEqual({ exists: true, role: 'viewer' })
  })
})
