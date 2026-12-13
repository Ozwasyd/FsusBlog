import { compileBackdropSource } from './compiler.ts'
import type { BackdropCompileResult, BackdropSource } from './types.ts'

export interface BackdropWorkerRequest {
  readonly id: number
  readonly source: BackdropSource
  readonly deadlineMs: number
}

export interface BackdropWorkerResponse {
  readonly id: number
  readonly result: BackdropCompileResult
}

self.onmessage = (event: MessageEvent<BackdropWorkerRequest>) => {
  const { id, source, deadlineMs } = event.data
  const result = compileBackdropSource(source, { deadlineMs })
  const transfer = result.ok ? [result.bakedPack.buffer] : []
  self.postMessage({ id, result } satisfies BackdropWorkerResponse, { transfer })
}
