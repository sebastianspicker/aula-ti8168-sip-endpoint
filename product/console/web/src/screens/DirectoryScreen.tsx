import { useCallback, useState } from 'react'
import { api } from '../api'
import type { ApiError, DirectoryRequest, JsonRecord, Role } from '../types'
import { isRecord, readNumber, readText } from '../types'
import { Button, EmptyState, ErrorNotices, Hint, Notice, Pending, RefreshButton, RemoveButton, useMessage } from '../components/ui'
import { useLivePolling } from '../hooks/useLivePolling'
import { directoryNameProblem } from '../forms'

const EMPTY_ENTRY: DirectoryRequest = {
  id: '', name: '', meeting_id: '', profile: 'zoom_direct', default_layout: 'full_screen'
}

// The gateway serves the directory itself, so its reads say nothing about the device.
const ignoreConnection = () => undefined

export function DirectoryScreen({ role, embedded = false }: { role: Role; embedded?: boolean }) {
  const [form, setForm] = useState<DirectoryRequest>(EMPTY_ENTRY)
  const [actionError, setActionError] = useState<ApiError | null>(null)
  const [message, setMessage] = useMessage()
  const [busy, setBusy] = useState(false)
  const loadDirectory = useCallback(async (signal: AbortSignal): Promise<JsonRecord> => (await api.directory(signal)).data, [])
  const { data: directory, error, refresh } = useLivePolling({ load: loadDirectory, onConnection: ignoreConnection })
  const entries = directory && Array.isArray(directory.entries) ? directory.entries.filter(isRecord) : []
  const revision = readNumber(directory, 'revision') ?? 0
  const canManage = role === 'admin'
  const nameProblem = form.name ? directoryNameProblem(form.name) : null
  const update = <K extends keyof DirectoryRequest>(key: K, value: DirectoryRequest[K]) =>
    setForm(previous => ({ ...previous, [key]: value }))
  const perform = async (operation: () => Promise<unknown>, success: string) => {
    setBusy(true); setActionError(null); setMessage(null)
    try {
      await operation(); setMessage(success); await refresh(); return true
    } catch (cause) {
      setActionError(cause as ApiError); return false
    } finally { setBusy(false) }
  }
  const save = async (event: React.FormEvent) => {
    event.preventDefault()
    if (directoryNameProblem(form.name)) return
    if (await perform(() => api.saveDirectory(form, revision), 'Directory entry saved.')) setForm(EMPTY_ENTRY)
  }
  const remove = (id: string) => perform(() => api.deleteDirectory(id, revision), 'Directory entry removed.')

  return <section className={embedded ? 'directory directory--embedded' : 'directory'} aria-labelledby="directory-title">
    <div className="page-heading"><div>{embedded ? <h2 id="directory-title">Directory</h2> : <h1 id="directory-title">Directory</h1>}<p>Saved meetings contain only non-sensitive dialing references.</p></div><RefreshButton onRefresh={refresh} /></div>
    <ErrorNotices action={actionError} reading={error} />{message && <Notice tone="success">{message}</Notice>}
    {!directory ? <Pending error={error} onRetry={refresh} /> : <div className="settings-layout">
      {entries.length === 0 ? <EmptyState title="Directory is empty">No safe directory entries are configured.</EmptyState> :
        <table className="data-table" aria-label="Device directory">
          <thead><tr><th scope="col">Name</th><th scope="col">Meeting ID</th><th scope="col">Policy</th><th scope="col">Action</th></tr></thead>
          <tbody>
          {entries.map((entry, index) => {
            const id = readText(entry, 'id') ?? `entry-${index}`
            const name = readText(entry, 'name') ?? 'Unlabelled entry'
            return <tr key={id}>
              <th scope="row">{name}</th>
              <td className="data-table__number" data-label="Meeting ID">{readText(entry, 'meeting_id') ?? 'Not reported'}</td>
              <td data-label="Policy">{[readText(entry, 'profile'), readText(entry, 'default_layout')].filter(Boolean).join(', ').replaceAll('_', ' ') || 'Not reported'}</td>
              <td className="data-table__action"><RemoveButton name={name} onRemove={() => remove(id)} disabled={!canManage} busy={busy} /></td>
            </tr>
          })}
          </tbody>
        </table>}
      {canManage ? <section className="settings-section" aria-labelledby="directory-editor-title">
        <h2 id="directory-editor-title">Create or update entry</h2>
        <form className="form-grid" onSubmit={event => void save(event)}>
          <label>Reference ID<input value={form.id} onChange={event => update('id', event.target.value.replace(/[^A-Za-z0-9_-]/g, ''))} maxLength={32} disabled={busy} required /></label>
          <label>Name<input value={form.name} onChange={event => update('name', event.target.value.replace(/[\\/@%]/g, ''))} maxLength={64} disabled={busy} required />{nameProblem && <small>{nameProblem}</small>}</label>
          <label>Meeting ID<input inputMode="numeric" pattern="[0-9]{9,11}" value={form.meeting_id} onChange={event => update('meeting_id', event.target.value.replace(/\D/g, ''))} minLength={9} maxLength={11} disabled={busy} required /></label>
          <label>Profile<select value={form.profile} onChange={event => update('profile', event.target.value as DirectoryRequest['profile'])} disabled={busy}><option value="zoom_direct">Zoom direct</option><option value="zoom_proxy">Zoom proxy</option><option value="private_lab">Private lab</option></select></label>
          <label>Default layout<select value={form.default_layout} onChange={event => update('default_layout', event.target.value as DirectoryRequest['default_layout'])} disabled={busy}><option value="full_screen">Full screen</option><option value="gallery">Gallery</option><option value="dual_video">Dual video</option></select></label>
          <Button variant="primary" type="submit" disabled={busy || revision < 1}>Save entry</Button>
        </form>
      </section> : <Hint>Only administrators can change directory entries.</Hint>}
    </div>}
    <Hint>Passcodes, host keys, participant codes, credentials, and SIP destinations are never stored in the directory.</Hint>
  </section>
}
