import { useCallback, useState } from 'react'
import { api } from '../api'
import { useLivePolling, type ConnectionState } from '../hooks/useLivePolling'
import type { ApiError, Role } from '../types'
import { readText } from '../types'
import { projectCallState } from '../statusProjection'
import { Button, ErrorNotice } from './ui'
import { DeviceActivities } from './DeviceActivities'

export function ActivityBar({ role, onRoom, onConnection }: { role: Role; onRoom: () => void; onConnection: (state: ConnectionState) => void }) {
  const load = useCallback(async (signal: AbortSignal) => (await api.status(signal)).data, [])
  const { data, error, refresh } = useLivePolling({ load, onConnection })
  const [busy, setBusy] = useState(false)
  const [failure, setFailure] = useState<ApiError | null>(null)
  const state = readText(data, 'call_state') ?? 'unknown'
  const { active } = projectCallState(state)
  const hangup = async () => {
    setBusy(true); setFailure(null)
    try { await api.hangup(); await refresh() }
    catch (cause) { setFailure(cause as ApiError) }
    finally { setBusy(false) }
  }
  return <aside className="activity-bar" aria-label="Room activities">
    <div className="activity-bar__states"><section className="room-activity" aria-label="Zoom activity"><div className="activity-heading"><h2>Zoom</h2><span>{error ? 'State unknown' : state}</span></div></section><DeviceActivities compact /></div>
    <div className="inline-actions"><Button onClick={onRoom}>Open Room</Button>{active && role !== 'viewer' && <Button variant="danger" disabled={busy} onClick={() => void hangup()}>Hang up</Button>}</div>
    <ErrorNotice error={failure} />
  </aside>
}
