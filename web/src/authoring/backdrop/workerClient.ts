import type { BackdropWorkerRequest, BackdropWorkerResponse } from './backdrop.worker.ts'
import { cloneBackdropSource, type BackdropCompileResult, type BackdropSource } from './types.ts'
import { getCompiledBackdropWasmModule } from './wasmKernel.ts'

export const BACKDROP_WORKER_TIMEOUT_MS = 40

interface PendingJob {
  readonly id: number
  readonly timer: ReturnType<typeof setTimeout>
  readonly resolve: (result: BackdropCompileResult) => void
  readonly startedAt: number
}

interface QueuedJob {
  readonly source: BackdropSource
  readonly timeoutMs: number
  readonly alreadyCloned: boolean
  readonly resolve: (result: BackdropCompileResult) => void
}

/**
 * Isolated Web Worker runner with a strict 40ms hard timeout circuit breaker.
 * Keeps a warm worker for fast ~1-3ms drag updates while terminating hung/over-budget
 * workers immediately at the 40ms deadline so the main editor UI never stalls.
 */
export class BackdropCompilerClient {
  private worker: Worker | null = null
  private compiledModule: WebAssembly.Module | null = null
  private nextId = 1
  private active: PendingJob | null = null
  private queued: QueuedJob | null = null
  private disposed = false

  prewarm(): void {
    if (this.disposed) return
    this.ensureWorker()
  }

  private ensureWorker(): Worker {
    if (this.worker) return this.worker
    const worker = new Worker(new URL('./backdrop.worker.ts', import.meta.url), { type: 'module' })
    if (this.compiledModule) {
      worker.postMessage({ kind: 'init', wasmModule: this.compiledModule } satisfies BackdropWorkerRequest)
    } else {
      const modPromise = getCompiledBackdropWasmModule()
      if (modPromise) {
        void modPromise.then(wasmModule => {
          this.compiledModule = wasmModule
          if (this.worker === worker && !this.disposed) {
            worker.postMessage({ kind: 'init', wasmModule } satisfies BackdropWorkerRequest)
          }
        }).catch(() => {})
      }
    }
    worker.onmessage = (event: MessageEvent<BackdropWorkerResponse>) => {
      const { id, result } = event.data
      if (!this.active || this.active.id !== id) return
      const job = this.active
      this.active = null
      clearTimeout(job.timer)
      job.resolve(result)
      this.drainQueue()
    }
    worker.onerror = () => {
      const job = this.active
      this.active = null
      this.terminateWorker()
      if (job) {
        clearTimeout(job.timer)
        job.resolve({
          ok: false,
          error: { code: 'INVALID_SOURCE', message: 'Backdrop compiler worker encountered an unexpected error.' },
          elapsedMs: performance.now() - job.startedAt,
        })
      }
      this.drainQueue()
    }
    this.worker = worker
    return worker
  }

  private terminateWorker(): void {
    if (this.worker) {
      this.worker.terminate()
      this.worker = null
    }
  }

  private dispatch(
    source: BackdropSource,
    timeoutMs: number,
    alreadyCloned: boolean,
    resolve: (result: BackdropCompileResult) => void,
  ): void {
    const id = this.nextId++
    const startedAt = performance.now()
    const worker = this.ensureWorker()

    const timer = setTimeout(() => {
      if (!this.active || this.active.id !== id) return
      this.active = null
      this.terminateWorker()
      resolve({
        ok: false,
        error: {
          code: 'TIMEOUT',
          message: `Backdrop formula compilation exceeded ${timeoutMs}ms timeout and was aborted.`,
        },
        elapsedMs: performance.now() - startedAt,
      })
      this.drainQueue()
    }, timeoutMs)

    this.active = { id, timer, resolve, startedAt }
    const request: BackdropWorkerRequest = {
      id,
      source: alreadyCloned ? source : cloneBackdropSource(source),
      deadlineMs: Math.max(8, timeoutMs - 2),
      ...(this.compiledModule ? { wasmModule: this.compiledModule } : {}),
    }
    worker.postMessage(request)
  }

  private drainQueue(): void {
    if (this.disposed || this.active || !this.queued) return
    const next = this.queued
    this.queued = null
    this.dispatch(next.source, next.timeoutMs, next.alreadyCloned, next.resolve)
  }

  compile(
    source: BackdropSource,
    timeoutMs = BACKDROP_WORKER_TIMEOUT_MS,
    options?: Readonly<{ alreadyCloned?: boolean }>,
  ): Promise<BackdropCompileResult> {
    if (this.disposed) {
      return Promise.resolve({
        ok: false,
        error: { code: 'TIMEOUT', message: 'Backdrop compiler client has been disposed.' },
        elapsedMs: 0,
      })
    }

    const alreadyCloned = options?.alreadyCloned === true
    return new Promise<BackdropCompileResult>(resolve => {
      if (this.active) {
        // Coalesce rapid updates behind the current in-flight compile (which finishes in <40ms or is killed at 40ms)
        if (this.queued) {
          this.queued.resolve({
            ok: false,
            error: { code: 'TIMEOUT', message: 'Superseded by newer edit.' },
            elapsedMs: 0,
          })
        }
        this.queued = { source, timeoutMs, alreadyCloned, resolve }
        return
      }
      this.dispatch(source, timeoutMs, alreadyCloned, resolve)
    })
  }

  dispose(): void {
    this.disposed = true
    if (this.queued) {
      this.queued.resolve({
        ok: false,
        error: { code: 'TIMEOUT', message: 'Backdrop compiler client has been disposed.' },
        elapsedMs: 0,
      })
      this.queued = null
    }
    if (this.active) {
      clearTimeout(this.active.timer)
      this.active = null
    }
    this.terminateWorker()
  }
}
