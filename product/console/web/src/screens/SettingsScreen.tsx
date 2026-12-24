import { UserPlus } from 'lucide-react'
import { useCallback, useEffect, useState, type ReactNode } from 'react'
import { api } from '../api'
import type { ApiError, JsonRecord, Role, SettingsRequest } from '../types'
import { isRecord, readNumber, readText } from '../types'
import { Button, EmptyState, ErrorNotices, Hint, Notice, Pending, RefreshButton, RemoveButton, useMessage, ValueRow } from '../components/ui'
import { useLivePolling } from '../hooks/useLivePolling'
import { accountTarget, SIP_PASSWORD_RULE, sipPasswordProblem } from '../forms'
import { registrationLabel } from '../statusProjection'

type SipData = { settings: JsonRecord; status: JsonRecord | null }
type AccountDraft = { username: string; password: string; role: Role | null }

const EMPTY_ACCOUNT: AccountDraft = { username: '', password: '', role: null }
const ignoreConnection = () => undefined

export function SettingsScreen({ role, onConnection, section = 'all', children }: {
  children?: ReactNode
  section?: 'all' | 'sip' | 'accounts'
  role: Role
  onConnection: (state: 'live' | 'stale' | 'offline') => void
}) {
  const [actionError, setActionError] = useState<ApiError | null>(null)
  const [message, setMessage] = useMessage()
  const [credential, setCredential] = useState({ username: '', password: '' })
  const [account, setAccount] = useState<AccountDraft>(EMPTY_ACCOUNT)
  const [settingsDraft, setSettingsDraft] = useState<Pick<SettingsRequest, 'profile' | 'media'>>({ profile: 'zoom_direct', media: 'managed' })
  const [busy, setBusy] = useState(false)
  // Accounts are served by the gateway alone, so they stay usable while the daemon is down.
  const loadSip = useCallback(async (signal: AbortSignal): Promise<SipData | null> => {
    if (section === 'accounts') return null
    const [settings, status] = await Promise.all([api.settings(signal), api.status(signal).catch(() => null)])
    return { settings: settings.data, status: status?.data ?? null }
  }, [section])
  const loadUsers = useCallback(async (signal: AbortSignal): Promise<JsonRecord | null> =>
    section === 'sip' ? null : (await api.users(signal)).data, [section])
  const sip = useLivePolling({ load: loadSip, onConnection: section === 'accounts' ? ignoreConnection : onConnection })
  const accounts = useLivePolling({ load: loadUsers, onConnection: ignoreConnection })
  const settings = sip.data?.settings ?? null
  const users = accounts.data
  const refresh = () => Promise.all([sip.refresh(), accounts.refresh()])
  const editable = role === 'admin'
  const settingsRevision = readNumber(settings, 'revision') ?? 1
  const accountRevision = readNumber(users, 'revision') ?? 0
  const accountRows = users && Array.isArray(users.users) ? users.users.filter(isRecord) : []
  const target = accountTarget(account, accountRows)
  const passwordProblem = sipPasswordProblem(credential.password)
  const reportedTls = readText(settings, 'tls')
  const reportedProfile = readText(settings, 'profile')
  const reportedMedia = readText(settings, 'media')
  const tlsPolicy = reportedTls === 'required' ? 'Required' :
    reportedTls === 'not_required' ? 'Not required' : 'Not reported'

  useEffect(() => {
    setSettingsDraft({
      profile: reportedProfile === 'zoom_proxy' || reportedProfile === 'private_lab' ? reportedProfile : 'zoom_direct',
      media: reportedMedia === 'disabled' ? 'disabled' : 'managed'
    })
  }, [reportedMedia, reportedProfile, settingsRevision])

  const perform = async (operation: () => Promise<unknown>, success: string, reload: () => Promise<unknown>) => {
    setBusy(true); setActionError(null); setMessage(null)
    try { await operation(); setMessage(success); await reload(); return true }
    catch (cause) { setActionError(cause as ApiError); return false }
    finally { setBusy(false) }
  }
  const replaceCredentials = async (event: React.FormEvent) => {
    event.preventDefault()
    if (passwordProblem) return
    if (await perform(() => api.replaceCredentials(credential.username, credential.password), 'SIP credential replacement was accepted.', sip.refresh)) setCredential({ username: '', password: '' })
  }
  const saveDeviceSettings = async () => {
    await perform(
      () => api.saveSettings({ revision: settingsRevision, ...settingsDraft }),
      'Device policy was applied.',
      sip.refresh
    )
  }
  const saveAccount = async (event: React.FormEvent) => {
    event.preventDefault()
    if (await perform(() => api.saveUser(account.username, account.password, target.role, accountRevision), 'Account state was saved.', accounts.refresh)) setAccount(EMPTY_ACCOUNT)
  }
  const deleteAccount = (username: string) =>
    perform(() => api.deleteUser(username, accountRevision), `Account ${username} was removed.`, accounts.refresh)

  return <section aria-labelledby="settings-title">
    {section === 'all' && <div className="page-heading"><div><h1 id="settings-title">Settings</h1><p>Live device policy, accounts, and write-only SIP credentials.</p></div><RefreshButton onRefresh={refresh} /></div>}
    <ErrorNotices action={actionError} reading={sip.error ?? accounts.error} />
    {message && <Notice tone="success">{message}</Notice>}
    <div className="settings-layout">{!settings && !users ? <Pending error={sip.error ?? accounts.error} onRetry={refresh} count={8} /> : <>
      {section !== 'accounts' && (!settings ? <Pending error={sip.error} onRetry={sip.refresh} count={8} /> : <><section className="settings-section">
        <h2>SIP profile</h2>
        <Hint>Changes are revision-bound and apply only while no call is active. SIP destinations and credentials are never returned to this console.</Hint>
        <label>Connection policy<select value={settingsDraft.profile} onChange={event => setSettingsDraft(value => ({ ...value, profile: event.target.value as SettingsRequest['profile'] }))} disabled={!editable || busy}><option value="zoom_direct">Zoom direct</option><option value="zoom_proxy">Zoom proxy</option><option value="private_lab">Private lab</option></select><small>Proxy mode requires separately provisioned write-only credentials.</small></label>
        <label>Media policy<select value={settingsDraft.media} onChange={event => setSettingsDraft(value => ({ ...value, media: event.target.value as SettingsRequest['media'] }))} disabled={!editable || busy}><option value="managed">Managed</option><option value="disabled">Disabled</option></select></label>
        <ValueRow label="TLS policy" value={tlsPolicy} />
        <ValueRow label="Registration" value={registrationLabel(sip.data?.status)} />
        <Button type="button" variant="primary" onClick={() => void saveDeviceSettings()} disabled={!editable || busy || settingsRevision < 1}>Apply policy</Button>
      </section>
      <section className="settings-section">
        <h2>Write-only SIP credentials</h2>
        <Hint>Stored credentials are never returned to this console.</Hint>
        <form className="form-grid" onSubmit={event => void replaceCredentials(event)}>
          <label>Replacement username<input autoComplete="username" value={credential.username} onChange={event => setCredential(value => ({ ...value, username: event.target.value }))} disabled={!editable || busy} required /></label>
          <label>Replacement password<input type="password" autoComplete="new-password" value={credential.password} onChange={event => setCredential(value => ({ ...value, password: event.target.value }))} minLength={12} maxLength={256} disabled={!editable || busy} required /><small>{credential.password && passwordProblem ? passwordProblem : SIP_PASSWORD_RULE}</small></label>
          <Button variant="primary" type="submit" disabled={!editable || busy}>Replace credentials</Button>
        </form>
      </section></>)}
      {section !== 'sip' && (!users ? <Pending error={accounts.error} onRetry={accounts.refresh} count={8} /> : <><section className="settings-section">
        <h2>Accounts</h2>
        {accountRows.length === 0 ? <EmptyState title="No account details">No configured account metadata was returned.</EmptyState> : <table className="data-table" aria-label="Device accounts">
          <thead><tr><th scope="col">Account</th><th scope="col">Role</th><th scope="col">Action</th></tr></thead>
          <tbody>{accountRows.map((entry, index) => {
            const username = readText(entry, 'username') ?? `Account ${index + 1}`
            return <tr key={username}><th scope="row">{username}</th><td data-label="Role">{readText(entry, 'role') ?? 'Not reported'}</td><td className="data-table__action"><RemoveButton name={username} onRemove={() => deleteAccount(username)} disabled={!editable} busy={busy} /></td></tr>
          })}</tbody>
        </table>}
        <ValueRow label="Account revision" value={accountRevision || 'Not reported'} />
        {settings && <ValueRow label="Settings revision" value={settingsRevision} />}
      </section>
      <section className="settings-section">
        <h2>Create or update account</h2>
        <form className="form-grid" onSubmit={event => void saveAccount(event)}>
          <label>Username<input autoComplete="off" value={account.username} onChange={event => {
            const username = event.target.value.replace(/[^A-Za-z0-9_-]/g, '')
            setAccount(value => ({ ...value, username, role: accountTarget({ username, role: null }, accountRows).exists ? null : value.role }))
          }} maxLength={32} disabled={!editable || busy} required /></label>
          <label>New password<input type="password" autoComplete="new-password" value={account.password} onChange={event => setAccount(value => ({ ...value, password: event.target.value }))} minLength={12} maxLength={256} disabled={!editable || busy} required /></label>
          <label>Role<select value={target.role} onChange={event => setAccount(value => ({ ...value, role: event.target.value as Role }))} disabled={!editable || busy}><option value="viewer">Viewer</option><option value="operator">Operator</option><option value="admin">Admin</option></select></label>
          <Button variant="primary" type="submit" disabled={!editable || busy || accountRevision < 1}><UserPlus aria-hidden="true" size={17} /> {target.exists ? 'Update account' : 'Create account'}</Button>
        </form>
      </section>
      <section className="settings-section">
        <h2>Device certificate</h2>
        <Hint>Certificate replacement requires the protected deployment workflow and is not exposed by this API.</Hint>
      </section></>)}
    </>}{children}</div>
    {!editable && <Hint>Only administrators can change accounts or credentials. Your role is {role}.</Hint>}
  </section>
}
