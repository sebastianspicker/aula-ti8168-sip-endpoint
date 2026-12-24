import { createElement, type FunctionComponent } from 'react'
import { renderToStaticMarkup } from 'react-dom/server'
import { afterEach, describe, expect, it, vi } from 'vitest'
import { api } from '../api'
import { CallsScreen } from './CallsScreen'
import { DiagnosticsScreen } from './DiagnosticsScreen'
import { DirectoryScreen } from './DirectoryScreen'
import { MediaScreen } from './MediaScreen'
import { SettingsScreen } from './SettingsScreen'

type Polling = { load: (signal: AbortSignal) => Promise<unknown>; onConnection: (state: string) => void }

// Static rendering runs no effects, so the polled data is supplied in call order.
const polling = vi.hoisted(() => ({ calls: [] as unknown[], data: [] as unknown[], error: null as unknown }))
vi.mock('../hooks/useLivePolling', () => ({
  useLivePolling: (options: unknown) => {
    polling.calls.push(options)
    return { data: polling.data[polling.calls.length - 1] ?? null, error: polling.error, refresh: async () => undefined }
  }
}))

afterEach(() => {
  polling.calls = []
  polling.data = []
  polling.error = null
  vi.restoreAllMocks()
})

function render<P extends object>(screen: FunctionComponent<P>, props: P, ...data: unknown[]) {
  polling.calls = []
  polling.data = data
  return renderToStaticMarkup(createElement(screen, props))
}
const loads = () => polling.calls as Polling[]
const ok = (data: Record<string, unknown>) => Promise.resolve({ data, revision: 1 })

const settings = { revision: 7, profile: 'zoom_direct', media: 'managed', tls: 'required' }
const status = { call_state: 'established', media_state: 'committed', sip: { transport: 'tls', registration: 'registered' } }
const users = { revision: 5, users: [{ username: 'admin', role: 'admin' }] }
const onConnection = () => undefined

describe('rows', () => {
  it('shows the registration state from the status', () => {
    const html = render(SettingsScreen, { role: 'admin', section: 'sip', onConnection }, { settings, status })
    expect(html).toContain('<span>Registration</span><strong class="">registered</strong>')
  })

  it('has no diagnostics rows for data the gateway never sends', () => {
    const html = render(DiagnosticsScreen, { onConnection }, {
      diagnostics: { console_version: '1', sip_version: '1', sbom: 'installed manifest' },
      events: { events: [{ id: 'call-state-1', type: 'call_state', message: 'idle' }] }, status
    })
    for (const label of ['Time not reported', 'CPU', 'Memory', 'Storage', 'Release version', 'SIP service'])
      expect(html).not.toContain(label)
    expect(html).toContain('installed manifest')
    expect(html).toContain('<li><strong>call_state</strong><span>idle</span></li>')
  })

  it('has no audio level row', () => {
    expect(render(MediaScreen, { onConnection }, { status, media: {}, preview: null })).not.toContain('Audio level')
  })

  it('has no call name or timer that the status cannot carry', () => {
    const active = { ...status, meeting_id: '123456789', elapsed_seconds: 65 }
    const html = render(CallsScreen, { role: 'admin', onConnection },
      { active, status: active, calls: null, directory: null, media: null, preview: null })
    expect(html).toContain('<h3>Connected call</h3>')
    expect(html).not.toContain('1:05')
  })
})

describe('connection reports', () => {
  it('does not report the connection from the directory, which the gateway serves itself', () => {
    const spy = vi.fn()
    render(DirectoryScreen, { role: 'admin', onConnection: spy } as { role: 'admin' }, { entries: [] })
    for (const call of loads()) call.onConnection('live')
    expect(spy).not.toHaveBeenCalled()
  })

  it('does not report the connection from the accounts section', () => {
    const spy = vi.fn()
    render(SettingsScreen, { role: 'admin', section: 'accounts', onConnection: spy })
    for (const call of loads()) call.onConnection('live')
    expect(spy).not.toHaveBeenCalled()
  })
})

describe('account management while the daemon is down', () => {
  it('reads no daemon data for the accounts section', async () => {
    const daemon = () => Promise.reject({ code: 'BACKEND_UNAVAILABLE', message: 'down', status: 503 })
    const read = vi.spyOn(api, 'settings').mockImplementation(daemon)
    vi.spyOn(api, 'status').mockImplementation(daemon)
    vi.spyOn(api, 'users').mockImplementation(() => ok(users))
    render(SettingsScreen, { role: 'admin', section: 'accounts', onConnection })
    await Promise.all(loads().map(call => call.load(new AbortController().signal)))
    expect(read).not.toHaveBeenCalled()
  })

  it('shows the accounts on the combined page although the settings cannot be read', () => {
    const html = render(SettingsScreen, { role: 'admin', onConnection }, null, users)
    expect(html).toContain('aria-label="Device accounts"')
  })
})

describe('forms', () => {
  const submits = (html: string) => (html.match(/<form class="form-grid">(?:(?!<\/form>).)*?type="submit"/g) ?? []).length

  it('submits the directory, credential and account forms with Enter', () => {
    expect(submits(render(DirectoryScreen, { role: 'admin' }, { revision: 1, entries: [] }))).toBe(1)
    expect(submits(render(SettingsScreen, { role: 'admin', onConnection }, { settings, status }, users))).toBe(2)
  })

  it('leaves empty fields to the browser checks', () => {
    const html = render(SettingsScreen, { role: 'admin', onConnection }, { settings, status }, users)
    for (const button of html.match(/<button[^>]*type="submit"[^>]*>/g) ?? []) expect(button).not.toContain('disabled')
  })

  it('states the SIP password rule', () => {
    expect(render(SettingsScreen, { role: 'admin', section: 'sip', onConnection }, { settings, status }))
      .toContain('12 to 256 ASCII characters, without quotes or backslashes.')
  })

  it('labels the account button by what it will do', () => {
    expect(render(SettingsScreen, { role: 'admin', section: 'accounts', onConnection }, null, users))
      .toContain('Create account</button>')
  })
})

describe('design', () => {
  const directory = { revision: 1, entries: [{ id: 'a', name: 'Board meeting', meeting_id: '93412345678' }] }

  it('names the entry in every remove button and labels the cells for a phone', () => {
    expect(render(DirectoryScreen, { role: 'admin' }, directory)).toContain('aria-label="Remove Board meeting"')
    expect(render(DirectoryScreen, { role: 'admin' }, directory)).toContain('data-label="Meeting ID">93412345678<')
    expect(render(SettingsScreen, { role: 'admin', section: 'accounts', onConnection }, null, users)).toContain('aria-label="Remove admin"')
  })

  it('offers another try instead of loading rows after a failure', () => {
    expect(render(CallsScreen, { role: 'admin', onConnection })).toContain('Loading device data')
    polling.error = { code: 'BACKEND_UNAVAILABLE', message: 'control daemon unavailable', status: 503 }
    for (const html of [render(CallsScreen, { role: 'admin', onConnection }), render(DirectoryScreen, { role: 'admin' }),
      render(MediaScreen, { onConnection }), render(DiagnosticsScreen, { onConnection }), render(SettingsScreen, { role: 'admin', onConnection })]) {
      expect(html).not.toContain('Loading device data')
      expect(html).toContain('Try again</button>')
      expect(html).toContain('<strong>Backend unavailable:</strong> control daemon unavailable')
    }
  })

  it('announces no permanent hint as news', () => {
    for (const html of [render(DirectoryScreen, { role: 'viewer' }, directory), render(SettingsScreen, { role: 'viewer', onConnection }, { settings, status }, users)])
      expect(html).not.toContain('role="status"')
  })

  it('has one red button in a call, and it hangs up', () => {
    const active = { ...status, audio_muted: false, video_transmit_enabled: true }
    const html = render(CallsScreen, { role: 'admin', onConnection },
      { active, status: active, calls: null, directory: null, media: null, preview: null })
    expect(html.match(/<button class="button button--danger[^>]*>.*?<\/button>/g)?.map(button => button.replace(/<[^>]*>/g, ''))).toEqual(['Hang up'])
  })
})
