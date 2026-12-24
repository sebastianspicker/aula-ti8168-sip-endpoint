import { useEffect, useState, type RefObject } from 'react'
import { api } from '../api'
import { PreviewController, type PreviewPlayerState } from './previewController'

export const PREVIEW_STREAM_PATH = '/zoom/api/v1/media/preview.flv'

export type { PreviewPlayerState }

export function usePreviewPlayer(
  video: RefObject<HTMLVideoElement | null>,
  streamPath: string | null,
  advertisedState: string
): PreviewPlayerState {
  const [state, setState] = useState<PreviewPlayerState>('idle')

  useEffect(() => {
    if (streamPath === null || !['idle', 'live'].includes(advertisedState)) {
      setState('idle')
      return
    }
    if (streamPath !== PREVIEW_STREAM_PATH || video.current === null) {
      setState('unavailable')
      return
    }

    const controller = new PreviewController(async refused => {
      const { default: mpegts } = await import('mpegts.js')
      const features = mpegts.getFeatureList()
      if (!mpegts.isSupported() || !features.mseLivePlayback ||
          !features.nativeMP4H264Playback) {
        return null
      }
      // Another tab may have signed in again.
      if (refused) await api.renewSession()
      // Read for each player: the token changes with a new session.
      const headers = api.previewStreamHeaders()
      if (headers === null) throw new Error('no session')
      const player = mpegts.createPlayer({
        type: 'flv', isLive: true, hasAudio: false, hasVideo: true,
        url: PREVIEW_STREAM_PATH, withCredentials: true
      }, {
        headers,
        enableWorker: false,
        enableWorkerForMSE: false,
        enableStashBuffer: false,
        lazyLoad: false,
        autoCleanupSourceBuffer: true,
        autoCleanupMaxBackwardDuration: 12,
        autoCleanupMinBackwardDuration: 4,
        liveSync: true,
        liveSyncMaxLatency: 2,
        liveSyncTargetLatency: 1,
        referrerPolicy: 'no-referrer'
      })
      return { player, events: mpegts.Events }
    }, video.current, setState)
    controller.start()

    return () => controller.stop()
  }, [advertisedState, streamPath, video])

  return state
}
