import { Grid2X2, Keyboard, Mic, MicOff, PhoneCall, PhoneOff, RefreshCw, Video, VideoOff } from 'lucide-react'
import { useCallback, useEffect, useState } from 'react'
import { api } from '../api'
import { ToneQueue } from '../toneQueue'
import { CallEvidence, SourceCounters } from '../components/CallEvidence'
import { previewLabel, projectCallState, projectMedia } from '../statusProjection'
import type { ApiError, CallRequest, JsonRecord, Role } from '../types'
import { isRecord, readText } from '../types'
import { Button, EmptyState, ErrorNotices, Freshness, Hint, Notice, Pending, RefreshButton, useMessage, ValueRow } from '../components/ui'
import { useLivePolling } from '../hooks/useLivePolling'

type CallData = { active: JsonRecord | null; calls: JsonRecord | null; directory: JsonRecord | null; media: JsonRecord | null; status: JsonRecord | null; preview: JsonRecord | null }
const EMPTY_FORM: CallRequest = { meeting_id: '', profile: 'zoom_direct', passcode: '', layout: 'full_screen', host_key: '', dial_code: '' }
const KEYS = ['1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '0', '#']

export function CallsScreen({ role, onConnection, embedded = false }: { embedded?: boolean; role: Role; onConnection: (state: 'live' | 'stale' | 'offline') => void }) {
  const [form, setForm] = useState<CallRequest>(EMPTY_FORM)
  const [actionError, setActionError] = useState<ApiError | null>(null)
  const [message, setMessage] = useMessage()
  const [busy, setBusy] = useState(false)
  const [keypadOpen, setKeypadOpen] = useState(false)

  const loadCalls = useCallback(async (signal: AbortSignal): Promise<CallData> => {
    const [status, calls, directory, preview] = await Promise.all([api.status(signal), api.calls(signal), api.directory(signal), embedded ? null : api.preview(signal).catch(() => null)])
    return { active: status.data, calls: calls.data, directory: directory.data, media: projectMedia(status.data), status: status.data, preview: preview?.data ?? null }
  }, [embedded])
  const { data, error, refresh } = useLivePolling({ load: loadCalls, onConnection })

  const active = data?.active
  const callState = readText(active, 'call_state') ?? readText(data?.status ?? null, 'call_state') ?? 'unknown'
  const callView = projectCallState(callState)
  const activeCall = callView.active
  const canOperate = role === 'operator' || role === 'admin'
  const videoEnabled = typeof data?.status?.video_transmit_enabled === 'boolean'
    ? data.status.video_transmit_enabled : null
  const audioMuted = typeof data?.status?.audio_muted === 'boolean'
    ? data.status.audio_muted : null
  const directoryEntries = isRecord(data?.directory) && Array.isArray(data.directory.entries)
    ? data.directory.entries.filter(isRecord) : []

  const updateForm = <K extends keyof CallRequest>(key: K, value: CallRequest[K]) => setForm(previous => ({ ...previous, [key]: value }))
  const perform = async (operation: () => Promise<unknown>, success: string, onSuccess?: () => void) => {
    setBusy(true); setActionError(null); setMessage(null)
    try { await operation(); onSuccess?.(); setMessage(success); await refresh() } catch (cause) { setActionError(cause as ApiError) } finally { setBusy(false) }
  }
  const onJoin = (event: React.FormEvent) => {
    event.preventDefault()
    void perform(() => api.joinCall(form), 'Join request sent to the device.', () => {
      setForm(previous => ({ ...previous, passcode: '', host_key: '', dial_code: '' }))
    })
  }
  const [tones] = useState(() => new ToneQueue(api.sendDtmf,
    tone => { setMessage(`Tone ${tone} sent.`); void refresh() },
    cause => setActionError(cause as ApiError)))
  const connected = ['connected', 'active', 'established'].includes(callState)
  const callEnded = !activeCall || callState === 'terminating'
  useEffect(() => { if (callEnded) tones.clear() }, [callEnded, tones])
  useEffect(() => () => tones.clear(), [tones])
  const onTone = (tone: string) => { setActionError(null); setMessage(null); tones.push(tone) }
  const onVideo = () => {
    if (videoEnabled === null) return
    const next = videoEnabled ? 'disabled' : 'enabled'
    void perform(() => api.setVideo(next), `Video transmit ${next}.`)
  }
  const onAudioMute = () => {
    if (audioMuted === null) return
    const next = !audioMuted
    void perform(() => api.setAudioMute(next), next ? 'Outbound audio muted.' : 'Outbound audio unmuted.')
  }

  return <section className={embedded ? "room-zoom" : undefined} aria-labelledby="calls-title"><div className="page-heading"><div>{embedded ? <h2 id="calls-title">Zoom</h2> : <><h1 id="calls-title">Calls</h1><p>Live call state is supplied by the device.</p></>}</div><RefreshButton onRefresh={refresh} /></div><ErrorNotices action={actionError} reading={error} />{message && <Notice tone="success">{message}</Notice>}
    {!data ? <Pending error={error} onRetry={refresh} count={embedded ? 3 : 7} /> : <div className="calls-grid">
      <details open={embedded ? undefined : true}><summary id="join-title">Join a meeting</summary><form className="form-grid" onSubmit={onJoin}>
        <label>Directory <select value="" onChange={event => {
          const entry = directoryEntries.find(item => readText(item, 'id') === event.target.value)
          if (!entry) return
          setForm(previous => ({ ...previous,
            meeting_id: readText(entry, 'meeting_id') ?? previous.meeting_id,
            profile: (readText(entry, 'profile') ?? previous.profile) as CallRequest['profile'],
            layout: (readText(entry, 'default_layout') ?? previous.layout) as CallRequest['layout']
          }))
        }} disabled={!canOperate || busy || directoryEntries.length === 0}><option value="">{directoryEntries.length === 0 ? 'No saved meetings' : 'Choose a saved meeting'}</option>{directoryEntries.map(entry => <option key={readText(entry, 'id') ?? readText(entry, 'meeting_id') ?? 'entry'} value={readText(entry, 'id') ?? ''}>{readText(entry, 'name') ?? 'Saved meeting'}</option>)}</select></label>
        <label>Meeting ID<input inputMode="numeric" pattern="[0-9]{9,11}" value={form.meeting_id} onChange={event => updateForm('meeting_id', event.target.value.replace(/\D/g, ''))} placeholder="9 to 11 digits" minLength={9} maxLength={11} required disabled={!canOperate || busy} /><small>Numbers only. This device accepts 9 to 11 digits.</small></label>
        <label><span>Passcode <span className="optional">optional</span></span><input type="password" inputMode="numeric" pattern="[0-9]*" value={form.passcode} onChange={event => updateForm('passcode', event.target.value.replace(/\D/g, ''))} maxLength={32} disabled={!canOperate || busy} /></label>
        <label>{embedded ? 'Meeting layout' : 'Layout'}<select value={form.layout} onChange={event => updateForm('layout', event.target.value as CallRequest['layout'])} disabled={!canOperate || busy}><option value="full_screen">Full screen</option><option value="gallery">Gallery</option><option value="dual_video">Dual video</option></select></label>
        <label><span>Host key <span className="optional">optional</span></span><input type="password" inputMode="numeric" value={form.host_key} onChange={event => updateForm('host_key', event.target.value.replace(/\D/g, ''))} maxLength={10} disabled={!canOperate || busy} /></label>
        <label><span>Dial or participant code <span className="optional">optional</span></span><input type="password" pattern="[A-Za-z0-9]+" value={form.dial_code} onChange={event => updateForm('dial_code', event.target.value.replace(/[^A-Za-z0-9]/g, ''))} maxLength={64} disabled={!canOperate || busy} /><small>Opaque Zoom-issued alphanumeric value. Delimiters are not accepted.</small></label>
        <label>Profile<select value={form.profile} onChange={event => updateForm('profile', event.target.value as CallRequest['profile'])} disabled={!canOperate || busy}><option value="zoom_direct">Zoom direct</option><option value="zoom_proxy">Zoom proxy</option><option value="private_lab">Private lab</option></select></label>
        {!canOperate && <Hint>Your {role} role can view call state but cannot start a call.</Hint>}
        <Button variant="primary" type="submit" disabled={!canOperate || busy}><PhoneCall aria-hidden="true" size={18} /> Join call</Button>
      </form>
      <h3 className="section-gap">Safe recents</h3><SafeRecents calls={data.calls} />
      </details>
      <section className="active-panel" aria-labelledby="active-title"><h2 id="active-title">Active call</h2>{activeCall ? <>
        <div className={connected ? 'call-card call-card--live' : 'call-card'}>
          <div className="call-card__state"><h3>{connected ? 'Connected call' : 'Call in progress'}</h3><Freshness state={!error && connected ? 'live' : 'stale'} label={`${error ? 'Last reported: ' : ''}${callState}`} /></div>
          {!embedded && <p className="call-card__details">{[readText(isRecord(active?.sip) ? active.sip : null, 'transport') ?? 'Transport not reported', readText(data.media, 'video_codec') ?? 'Video codec not reported', readText(data.media, 'audio_codec') ?? 'Audio codec not reported'].join(', ')}</p>}
          <div className="control-grid">
            <Button className={audioMuted ? 'button--on' : ''} onClick={onAudioMute} disabled={!canOperate || busy || audioMuted === null} title={audioMuted === null ? 'The device did not report audio mute state.' : undefined}>{audioMuted ? <Mic aria-hidden="true" size={20} /> : <MicOff aria-hidden="true" size={20} />}{audioMuted === null ? 'Mute state unavailable' : audioMuted ? (embedded ? 'Unmute meeting' : 'Unmute audio') : (embedded ? 'Mute meeting' : 'Mute audio')}</Button>
            <Button className={videoEnabled === false ? 'button--on' : ''} onClick={onVideo} disabled={!canOperate || busy || videoEnabled === null} title={videoEnabled === null ? 'The device did not report video transmit state.' : undefined}>{videoEnabled === false ? <Video aria-hidden="true" size={20} /> : <VideoOff aria-hidden="true" size={20} />}{videoEnabled === null ? 'Video state unavailable' : videoEnabled ? 'Stop video' : 'Start video'}</Button>
            <Button onClick={() => setKeypadOpen(value => !value)} aria-expanded={keypadOpen} disabled={!canOperate}><Keyboard aria-hidden="true" size={20} />Keypad</Button>
            <Button onClick={() => void perform(api.cycleLayout, 'Zoom layout cycle requested.')} disabled={!canOperate || busy}><Grid2X2 aria-hidden="true" size={20} />{embedded ? 'Next meeting layout' : 'Next layout'}</Button>
          </div>
          {keypadOpen && <div className="keypad" role="group" aria-label="DTMF keypad">{KEYS.map(tone => <Button key={tone} onClick={() => onTone(tone)} disabled={!canOperate}>{tone}</Button>)}</div>}
          <Button variant="danger" className="hangup" onClick={() => void perform(api.hangup, 'Hang-up request sent.')} disabled={!canOperate || busy}><PhoneOff aria-hidden="true" size={20} />Hang up</Button>
          <Button variant="quiet" className="span-all" onClick={() => void perform(api.requestKeyframe, 'Local keyframe requested.')} disabled={!canOperate || busy}><RefreshCw aria-hidden="true" size={18} />Request keyframe</Button>
        </div>
      </> : <EmptyState title={callView.emptyTitle}>{callView.emptyDescription}</EmptyState>}</section>
      {!embedded && <LiveHealth media={data.media} status={data.status} preview={data.preview} stale={error !== null} />}
    </div>}</section>
}

function SafeRecents({ calls }: { calls: JsonRecord | null }) {
  const values = isRecord(calls) && Array.isArray(calls.recents) ? calls.recents.filter(isRecord) : []
  if (values.length === 0) return <EmptyState title="No safe recent calls">The device has not reported non-sensitive recent-call metadata.</EmptyState>
  return <ul className="open-list">{values.map((item, index) => <li key={`${readText(item, 'id') ?? 'recent'}-${index}`}><span>{readText(item, 'name') ?? 'Recent call'}</span><small>{[readText(item, 'profile'), readText(item, 'default_layout')].filter(Boolean).join(', ').replaceAll('_', ' ') || 'Call policy not reported'}</small></li>)}</ul>
}

function LiveHealth({ media, status, preview, stale }: { media: JsonRecord | null; status: JsonRecord | null; preview: JsonRecord | null; stale: boolean }) {
  return <aside className="health-rail" aria-labelledby="health-title"><h2 id="health-title">Live health</h2>
    <CallEvidence status={status} stale={stale} />
    <ValueRow label="Snapshot" value={stale ? 'Stale — refresh failed' : 'Latest authenticated response'} />
    <ValueRow label="Media security" value={readText(media, 'rtp') ?? 'No negotiated security reported'} />
    <ValueRow label="Audio direction" value={readText(media, 'audio_direction')} />
    <ValueRow label="Video direction" value={readText(media, 'video_direction')} />
    <SourceCounters status={status} />
    <ValueRow label="Local preview" value={previewLabel(preview)} />
    <p className="honesty-note">Local preview is independent of the SIP call. Receive rendering describes device output, not outgoing media.</p>
    <ValueRow label="Receive audio renderer" value={readText(media, 'audio_renderer') ?? 'Not reported'} />
    <ValueRow label="Receive video renderer" value={readText(media, 'video_renderer') ?? 'Not reported'} />
    <ValueRow label="AEC" value={readText(media, 'aec') ?? 'Not reported'} />
    <p className="honesty-note">Round-trip timing and remote reception are not reported by this status API.</p>
  </aside>
}
