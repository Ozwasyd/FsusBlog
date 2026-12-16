import { compileBackdropSource } from './compiler.ts'
import type { BackdropCompileResult, BackdropSource } from './types.ts'
import {
  compileBackdropWithWasm,
  initBackdropWasm,
  initBackdropWasmFromModule,
  isBackdropWasmReady,
} from './wasmKernel.ts'

export type BackdropWorkerRequest =
  | {
      readonly kind: 'init'
      readonly wasmModule: WebAssembly.Module
    }
  | {
      readonly kind?: 'compile'
      readonly id: number
      readonly source: BackdropSource
      readonly deadlineMs: number
      readonly wasmModule?: WebAssembly.Module
    }

export interface BackdropWorkerResponse {
  readonly id: number
  readonly result: BackdropCompileResult
}

let wasmBoot: Promise<boolean> | null = null

self.onmessage = async (event: MessageEvent<BackdropWorkerRequest>) => {
  const msg = event.data
  if (msg.kind === 'init') {
    if (!wasmBoot && !isBackdropWasmReady()) {
      wasmBoot = initBackdropWasmFromModule(msg.wasmModule).catch(() => false)
    }
    return
  }
  const { id, source, deadlineMs, wasmModule } = msg
  if (!isBackdropWasmReady()) {
    if (!wasmBoot) {
      wasmBoot = (wasmModule ? initBackdropWasmFromModule(wasmModule) : initBackdropWasm()).catch(() => false)
    }
    // Bound cold Wasm instantiation so a slow first-frame fetch/compile cannot exhaust the 40ms worker deadline;
    // wasmBoot completes in the background while the first frame falls back cleanly to the TS compiler.
    const waitCapMs = Math.max(4, Math.min(12, Math.floor(deadlineMs * 0.3)))
    await Promise.race([wasmBoot, new Promise<void>(resolve => setTimeout(resolve, waitCapMs))])
  }
  const result = compileBackdropWithWasm(source) ?? compileBackdropSource(source, { deadlineMs })
  const transfer = result.ok ? [result.bakedPack.buffer] : []
  self.postMessage({ id, result } satisfies BackdropWorkerResponse, { transfer })
}
