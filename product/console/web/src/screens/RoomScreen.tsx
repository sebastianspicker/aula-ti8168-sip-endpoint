import { BookUser } from 'lucide-react'
import { useState } from 'react'
import { CallsScreen } from './CallsScreen'
import { DirectoryScreen } from './DirectoryScreen'
import { RoomPreview } from '../components/RoomPreview'
import { DeviceActivities } from '../components/DeviceActivities'
import { Button, Hint } from '../components/ui'
import type { Role } from '../types'
import type { ConnectionState } from '../hooks/useLivePolling'

export function RoomScreen({ role, onConnection }: { role: Role; onConnection: (state: ConnectionState) => void }) {
  const [directory, setDirectory] = useState(false)
  return <section aria-labelledby="room-title">
    <div className="page-heading"><div><h1 id="room-title">Room</h1><p>Preview and room activities.</p></div><Button onClick={() => setDirectory(value => !value)} aria-expanded={directory}><BookUser aria-hidden="true" size={18} />Meeting directory</Button></div>
    {directory && <DirectoryScreen role={role} embedded />}
    <div className="room-layout">
      <div className="room-layout__call"><CallsScreen role={role} onConnection={onConnection} embedded /></div>
      <div className="room-layout__source">
        <RoomPreview />
        <Hint>Local preview is independent of the meeting. It does not verify what remote participants receive.</Hint>
      </div>
      <div className="room-layout__devices"><DeviceActivities /></div>
    </div>
  </section>
}
