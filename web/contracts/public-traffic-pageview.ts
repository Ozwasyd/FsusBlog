import { encodeFrame } from './aeds.ts'
import { PodWriter } from './binary.ts'
import { FrameType, WireRoutes } from './wire-constants.generated.ts'

export function sendPublicTrafficPageview(path: string): void {
  if (typeof fetch !== 'function' || !path || path.length > 128) return
  try {
    const writer = new PodWriter()
    writer.text(path, 128)
    const frame = encodeFrame(FrameType.PublicTrafficPageview, writer.finish())
    void fetch(WireRoutes.PublicTrafficPageview, {
      method: 'POST',
      headers: { 'Content-Type': 'application/octet-stream' },
      body: frame,
      keepalive: true,
      credentials: 'same-origin',
    }).catch(() => {})
  } catch {
    // Never interrupt public reading navigation on telemetry errors.
  }
}
