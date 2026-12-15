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
    await wasmBoot
  }
  const result = compileBackdropWithWasm(source) ?? compileBackdropSource(source, { deadlineMs })
  const transfer = result.ok ? [result.bakedPack.buffer] : []
  self.postMessage({ id, result } satisfies BackdropWorkerResponse, { transfer })
}
