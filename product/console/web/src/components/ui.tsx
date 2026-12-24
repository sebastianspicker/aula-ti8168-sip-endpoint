import { useEffect, useRef, useState, type ComponentProps, type ReactNode } from 'react'
import { AlertCircle, CheckCircle2, Info, LoaderCircle, RefreshCw, Trash2, TriangleAlert, WifiOff } from 'lucide-react'
import type { ApiError } from '../types'

export function Button({ variant = 'secondary', className = '', ...props }: ComponentProps<'button'> & { variant?: 'primary' | 'secondary' | 'quiet' | 'danger' }) {
  return <button className={`button button--${variant} ${className}`} {...props} />
}

/** On a phone only the icon is visible; the label stays for screen readers. */
export function RefreshButton({ onRefresh }: { onRefresh: () => unknown }) {
  return <Button className="refresh" onClick={() => void onRefresh()}><RefreshCw aria-hidden="true" size={18} /><span>Refresh</span></Button>
}

const NOTICE_ICONS = { info: Info, error: AlertCircle, warning: TriangleAlert, success: CheckCircle2 }

/** Something that has just happened or changed. Permanent explanations are a Hint. */
export function Notice({ children, tone = 'info' }: { children: ReactNode; tone?: 'info' | 'error' | 'warning' | 'success' }) {
  const Icon = NOTICE_ICONS[tone]
  return <div className={`notice notice--${tone}`} role={tone === 'error' ? 'alert' : 'status'}><Icon aria-hidden="true" size={18} /><span>{children}</span></div>
}

export function Hint({ children }: { children: ReactNode }) {
  return <p className="hint">{children}</p>
}

export function ErrorNotice({ error }: { error: ApiError | null }) {
  if (!error) return null
  const code = error.code.replaceAll('_', ' ').toLowerCase()
  return <Notice tone="error"><strong>{code.charAt(0).toUpperCase() + code.slice(1)}:</strong> {error.message}</Notice>
}

/** The failed action and the failed reading, once if they are the same. */
export function ErrorNotices({ action, reading }: { action: ApiError | null; reading: ApiError | null }) {
  return <><ErrorNotice error={reading} />{action?.code !== reading?.code && <ErrorNotice error={action} />}</>
}

const MESSAGE_MS = 8_000

/** A confirmation that leaves by itself, so that it never describes an older action. */
export function useMessage() {
  const [message, setMessage] = useState<string | null>(null)
  useEffect(() => {
    if (message === null) return
    const timer = setTimeout(() => setMessage(null), MESSAGE_MS)
    return () => clearTimeout(timer)
  }, [message])
  return [message, setMessage] as const
}

export function LoadingRows({ count = 3 }: { count?: number }) {
  return <div aria-label="Loading device data" aria-live="polite" role="status" className="loading-rows">{Array.from({ length: count }, (_, index) => <div aria-hidden="true" className="skeleton" key={index} />)}</div>
}

/** Before the first data: loading rows, or after a failure a way to try again. */
export function Pending({ error, onRetry, count }: { error: ApiError | null; onRetry: () => unknown; count?: number }) {
  if (!error) return <LoadingRows count={count} />
  return <div className="pending"><Button onClick={() => void onRetry()}><RefreshCw aria-hidden="true" size={18} />Try again</Button></div>
}

export function EmptyState({ title, children }: { title: string; children: ReactNode }) {
  return <div className="empty-state"><h3>{title}</h3><p>{children}</p></div>
}

export function Freshness({ state, label }: { state: 'live' | 'stale' | 'offline' | 'loading'; label: string }) {
  const Icon = state === 'offline' ? WifiOff : state === 'loading' ? LoaderCircle : state === 'live' ? CheckCircle2 : AlertCircle
  return <span className={`freshness freshness--${state}`}><Icon aria-hidden="true" size={16} className={state === 'loading' ? 'spin' : ''} />{label}</span>
}

export function ValueRow({ label, value, tone }: { label: string; value: ReactNode; tone?: 'success' | 'warning' | 'danger' }) {
  return <div className="value-row"><span>{label}</span><strong className={tone ? `text-${tone}` : ''}>{value}</strong></div>
}

const focusIsLost = () => document.activeElement === null || document.activeElement === document.body

/** Asks once more in place. The focus follows from Remove to Confirm and back, and to the page once the row is gone. */
export function RemoveButton({ name, onRemove, disabled, busy }: { name: string; onRemove: () => Promise<boolean>; disabled: boolean; busy: boolean }) {
  const [asking, setAsking] = useState(false)
  const button = useRef<HTMLButtonElement>(null)
  // The button that had the focus was replaced or disabled by this row's own action.
  const following = useRef(false)
  useEffect(() => {
    if (!following.current || busy) return
    following.current = false
    if (focusIsLost()) button.current?.focus()
  }, [asking, busy])
  useEffect(() => () => { if (following.current && focusIsLost()) document.getElementById('main-content')?.focus() }, [])
  const ask = (next: boolean) => { following.current = true; setAsking(next) }
  const remove = async () => {
    following.current = true
    if (await onRemove()) ask(false)
  }
  if (!asking) return <Button ref={button} variant="quiet" className="button--remove" aria-label={`Remove ${name}`} onClick={() => ask(true)} disabled={disabled || busy}><Trash2 aria-hidden="true" size={16} />Remove</Button>
  return <span className="inline-actions"><Button ref={button} variant="danger" aria-label={`Confirm: remove ${name}`} onClick={() => void remove()} disabled={busy}>Confirm</Button><Button onClick={() => ask(false)} disabled={busy}>Cancel</Button></span>
}
