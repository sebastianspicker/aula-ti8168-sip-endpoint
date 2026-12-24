import { useState } from 'react'
import { SettingsScreen } from './SettingsScreen'
import { DiagnosticsScreen } from './DiagnosticsScreen'
import { Hint } from '../components/ui'
import { OemCredentials } from '../components/OemCredentials'
import type { Role } from '../types'
import type { ConnectionState } from '../hooks/useLivePolling'

const GROUPS = ['Calling', 'Accounts', 'Diagnostics'] as const
type Group = typeof GROUPS[number]

export function UnifiedSettingsScreen({ role, onConnection }: { role: Role; onConnection: (state: ConnectionState) => void }) {
  const [group, setGroup] = useState<Group>('Calling')
  if (role !== 'admin') return <section><h1>Settings</h1><Hint>An administrator account is required to configure the console.</Hint></section>
  return <section aria-labelledby="unified-settings-title">
    <div className="page-heading"><div><h1 id="unified-settings-title">Settings</h1><p>Calling, accounts, and diagnostics.</p></div></div>
    <div className="settings-groups" role="group" aria-label="Settings groups">{GROUPS.map(item => <button className="settings-group" key={item} aria-pressed={item === group} onClick={() => setGroup(item)}>{item}</button>)}</div>
    {group === 'Calling' && <SettingsScreen section="sip" role={role} onConnection={onConnection} />}
    {group === 'Accounts' && <SettingsScreen section="accounts" role={role} onConnection={onConnection}><OemCredentials /></SettingsScreen>}
    {group === 'Diagnostics' && <DiagnosticsScreen onConnection={onConnection} embedded />}
    <p className="section-gap"><a href="#legacy" onClick={() => window.location.assign(`${window.location.pathname}#legacy`)}>Previous Zoom console</a></p>
  </section>
}
