import { compileBackdropSource } from './compiler.ts'
import type { BackdropCompileResult, BackdropSource } from './types.ts'
import { compileBackdropWithWasm, initBackdropWasm, isBackdropWasmReady } from './wasmKernel.ts'

export interface BackdropWorkerRequest {
  readonly id: number
  readonly source: BackdropSource
  readonly deadlineMs: number
}

export interface BackdropWorkerResponse {
  readonly id: number
  readonly result: BackdropCompileResult
}

// Kick off eager ~1ms wasm32 instantiation as soon as the worker spawns.
const wasmBoot = initBackdropWasm().catch(() => false)

self.onmessage = async (event: MessageEvent<BackdropWorkerRequest>) => {
  const { id, source, deadlineMs } = event.data
  if (!isBackdropWasmReady()) {
    await wasmBoot
  }
  const result = compileBackdropWithWasm(source) ?? compileBackdropSource(source, { deadlineMs })
  const transfer = result.ok ? [result.bakedPack.buffer] : []
  self.postMessage({ id, result } satisfies BackdropWorkerResponse, { transfer })
}
