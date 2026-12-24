import { useCallback, useEffect, useRef, useState } from 'react'
import { api } from './api'
import { homeView, initialSessionError, routeForHash, signOut } from './appState'
import { AppShell } from './components/AppShell'
import { Auth } from './components/Auth'
import { CallsScreen } from './screens/CallsScreen'
import { DiagnosticsScreen } from './screens/DiagnosticsScreen'
import { DirectoryScreen } from './screens/DirectoryScreen'
import { MediaScreen } from './screens/MediaScreen'
import { RoomScreen } from './screens/RoomScreen'
import { UnifiedSettingsScreen } from './screens/UnifiedSettingsScreen'
import { CollectionScreen } from './screens/CollectionScreen'
import { ActivityBar } from './components/ActivityBar'
import { ErrorNotice } from './components/ui'
import { SettingsScreen } from './screens/SettingsScreen'
import type { ApiError, Page, Role } from './types'

export default function App() {
  const [role, setRole] = useState<Role | null>(null)
  const [checkingSession, setCheckingSession] = useState(true)
  const [{ legacy, page }, setView] = useState(() => routeForHash(window.location.hash) ?? homeView({ legacy: false }))
  useEffect(() => {
    const change = () => { const route = routeForHash(window.location.hash); if (route) setView(route) }
    window.addEventListener('hashchange', change)
    return () => window.removeEventListener('hashchange', change)
  }, [])
  const [connection, setConnection] = useState<'live' | 'stale' | 'offline' | 'loading'>('loading')
  const [sessionError, setSessionError] = useState<ApiError | null>(null)
  const [logoutError, setLogoutError] = useState<ApiError | null>(null)
  const roleRef = useRef(role)
  roleRef.current = role
  const leave = useCallback(() => { setRole(null); setView(homeView); setConnection('loading'); setSessionError(null); setLogoutError(null) }, [])
  useEffect(() => {
    api.onSessionEnded = leave
    // A refreshed session may belong to another account, whose role must not inherit this page.
    api.onSessionRefreshed = next => { if (next !== roleRef.current) { setRole(next); setView(homeView) } }
    return () => { api.onSessionEnded = null; api.onSessionRefreshed = null }
  }, [leave])
  useEffect(() => { let active = true; void api.session().then(result => { if (active) setRole(result.data.role) }).catch(cause => { if (active) setSessionError(initialSessionError(cause)) }).finally(() => { if (active) setCheckingSession(false) }); return () => { active = false } }, [])
  const logout = useCallback(() => { setLogoutError(null); void signOut(() => api.logout(), leave).then(setLogoutError) }, [leave])
  const setPageAndFocus = useCallback((next: Page) => { setView(view => ({ ...view, page: next })); setLogoutError(null); requestAnimationFrame(() => document.querySelector<HTMLElement>('#main-content')?.focus()) }, [])
  const onConnection = useCallback((next: 'live' | 'stale' | 'offline') => { setConnection(next) }, [])
  if (checkingSession) return <div className="session-loading" role="status">Checking protected device session…</div>
  if (!role) return <Auth initialError={sessionError} onAuthenticated={setRole} />
  const shared = { onConnection }
  const screen = page === 'room' ? <RoomScreen role={role} {...shared} /> : page === 'library' || page === 'schedule' ? <CollectionScreen key={page} page={page} /> : page === 'settings' && !legacy ? <UnifiedSettingsScreen role={role} {...shared} /> : page === 'calls' ? <CallsScreen role={role} {...shared} /> : page === 'directory' ? <DirectoryScreen role={role} /> : page === 'media' ? <MediaScreen {...shared} /> : page === 'settings' ? <SettingsScreen role={role} {...shared} /> : <DiagnosticsScreen {...shared} />
  return <AppShell legacy={legacy} page={page} onPage={setPageAndFocus} role={role} connection={legacy && page === 'directory' ? null : connection} onLogout={logout}><ErrorNotice error={logoutError} />{!legacy && page !== 'room' && <ActivityBar onConnection={onConnection} role={role} onRoom={() => setPageAndFocus('room')} />}{screen}{legacy && <p className="section-gap"><a href="#">Back to the current console</a></p>}</AppShell>
}
