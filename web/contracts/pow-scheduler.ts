export type PowWorkerTask =
  | { salt: string; clientNonce: string; difficulty: number; algorithm?: 'sha384' | 'sha256'; maxNonces?: number; timeoutMs?: number; startNonce?: number; stride?: number }
  | { prefix: string; suffix: string; difficulty: number; algorithm?: 'sha384' | 'sha256'; maxNonces?: number; timeoutMs?: number; startNonce?: number; stride?: number };

export const POW_WORKER_IDLE_MS = 60_000;
export const MAX_IDLE_POW_WORKERS = 8;
export const MAX_ACTIVE_POW_WORKERS = 8;
export const MAX_QUEUED_POW_TASKS = 32;
const POW_WORKER_CHUNK = 32_768;
const POW_MULTICORE_MIN_DIFFICULTY = 14;

export interface PowWorkerLike {
  onmessage: ((event: MessageEvent<unknown>) => unknown) | null;
  onerror: ((event: ErrorEvent) => unknown) | null;
  onmessageerror?: ((event: MessageEvent<unknown>) => unknown) | null;
  postMessage(message: unknown): void;
  terminate(): void;
}

export interface PowSchedulerOptions {
  maxActiveWorkers?: number;
  maxIdleWorkers?: number;
  maxQueueLength?: number;
  idleTimeoutMs?: number;
  getHardwareConcurrency?: () => number;
  createWorker: () => PowWorkerLike;
  now?: () => number;
  setTimeout?: (callback: () => void, ms: number) => unknown;
  clearTimeout?: (handle: unknown) => void;
}

export interface PowSchedulerSnapshot {
  activeWorkers: number;
  idleWorkers: number;
  queuedTasks: number;
  activeBudget: number;
  peakActiveWorkers: number;
}

type IdlePowWorker = { worker: PowWorkerLike; timer: unknown };
type QueuedPowTask = {
  desired: number;
  deadline: number;
  isSettled: () => boolean;
  isAborted: () => boolean;
  onAbort: () => void;
  onTimeout: () => void;
  start: (granted: number) => void;
};

function safeTerminate(worker: PowWorkerLike): void {
  try {
    worker.terminate();
  } catch {
    // Ignore teardown errors from an already-closed or faulty worker.
  }
}

function abortReason(signal: AbortSignal): unknown {
  try {
    signal.throwIfAborted();
  } catch (error) {
    return error;
  }
  return new DOMException('The operation was aborted.', 'AbortError');
}

function desiredPowWorkerCount(task: PowWorkerTask, activeBudget: number): number {
  if (task.difficulty < POW_MULTICORE_MIN_DIFFICULTY) return 1;
  if (task.startNonce !== undefined || task.stride !== undefined) return 1;
  const maxByBudget = task.maxNonces !== undefined
    ? Math.max(1, Math.ceil(task.maxNonces / POW_WORKER_CHUNK))
    : activeBudget;
  return Math.max(1, Math.min(activeBudget, maxByBudget));
}

export class PowWorkerScheduler {
  private readonly maxActiveWorkers: number;
  private readonly maxIdleWorkers: number;
  private readonly maxQueueLength: number;
  private readonly idleTimeoutMs: number;
  private readonly getHardwareConcurrency: () => number;
  private readonly createWorker: () => PowWorkerLike;
  private readonly now: () => number;
  private readonly scheduleTimeout: (callback: () => void, ms: number) => unknown;
  private readonly cancelTimeout: (handle: unknown) => void;
  private readonly idleWorkers: IdlePowWorker[] = [];
  private readonly seededSha384Workers = new WeakSet<PowWorkerLike>();
  private readonly seededSha256Workers = new WeakSet<PowWorkerLike>();
  private readonly waitQueue: QueuedPowTask[] = [];
  private activeWorkers = 0;
  private peakActiveWorkers = 0;
  private draining = false;

  constructor(options: PowSchedulerOptions) {
    this.maxActiveWorkers = Math.max(1, Math.floor(options.maxActiveWorkers ?? MAX_ACTIVE_POW_WORKERS));
    this.maxIdleWorkers = Math.max(0, Math.floor(options.maxIdleWorkers ?? MAX_IDLE_POW_WORKERS));
    this.maxQueueLength = Math.max(0, Math.floor(options.maxQueueLength ?? MAX_QUEUED_POW_TASKS));
    this.idleTimeoutMs = Math.max(0, options.idleTimeoutMs ?? POW_WORKER_IDLE_MS);
    this.getHardwareConcurrency = options.getHardwareConcurrency ?? (() => (
      typeof navigator !== 'undefined' ? navigator.hardwareConcurrency : 2
    ));
    this.createWorker = options.createWorker;
    this.now = options.now ?? (() => (
      typeof performance !== 'undefined' && typeof performance.now === 'function'
        ? performance.now()
        : Date.now()
    ));
    this.scheduleTimeout = options.setTimeout ?? ((cb, ms) => globalThis.setTimeout(cb, ms));
    this.cancelTimeout = options.clearTimeout ?? (handle => globalThis.clearTimeout(handle as ReturnType<typeof setTimeout>));
  }

  activeBudget(): number {
    const raw = this.getHardwareConcurrency();
    const hw = Number.isFinite(raw) && raw >= 1 ? Math.floor(raw) : 2;
    return Math.max(1, Math.min(Math.max(1, hw - 1), this.maxActiveWorkers));
  }

  snapshot(): PowSchedulerSnapshot {
    return {
      activeWorkers: this.activeWorkers,
      idleWorkers: this.idleWorkers.length,
      queuedTasks: this.waitQueue.length,
      activeBudget: this.activeBudget(),
      peakActiveWorkers: this.peakActiveWorkers,
    };
  }

  dispose(): void {
    while (this.idleWorkers.length > 0) {
      const entry = this.idleWorkers.pop()!;
      this.cancelTimeout(entry.timer);
      safeTerminate(entry.worker);
    }
  }

  private acquireWorker(): PowWorkerLike {
    const pooled = this.idleWorkers.pop();
    if (pooled) {
      this.cancelTimeout(pooled.timer);
      return pooled.worker;
    }
    return this.createWorker();
  }

  private releaseIdleWorker(worker: PowWorkerLike): void {
    if (this.idleWorkers.length >= this.maxIdleWorkers) {
      safeTerminate(worker);
      return;
    }
    const entry: IdlePowWorker = {
      worker,
      timer: this.scheduleTimeout(() => {
        const idx = this.idleWorkers.indexOf(entry);
        if (idx >= 0) this.idleWorkers.splice(idx, 1);
        safeTerminate(worker);
      }, this.idleTimeoutMs),
    };
    this.idleWorkers.push(entry);
  }

  private releasePermits(count: number): void {
    if (count <= 0) return;
    this.activeWorkers = Math.max(0, this.activeWorkers - count);
    this.drainQueue();
  }

  private drainQueue(): void {
    if (this.draining) return;
    this.draining = true;
    try {
      while (this.waitQueue.length > 0) {
        const waiter = this.waitQueue[0];
        if (waiter.isSettled()) {
          this.waitQueue.shift();
          continue;
        }
        if (waiter.isAborted()) {
          this.waitQueue.shift();
          waiter.onAbort();
          continue;
        }
        if (waiter.deadline - this.now() <= 0) {
          this.waitQueue.shift();
          waiter.onTimeout();
          continue;
        }
        const budget = this.activeBudget();
        const available = budget - this.activeWorkers;
        if (available <= 0) break;
        this.waitQueue.shift();
        const granted = Math.max(1, Math.min(waiter.desired, available));
        this.activeWorkers += granted;
        if (this.activeWorkers > this.peakActiveWorkers) {
          this.peakActiveWorkers = this.activeWorkers;
        }
        waiter.start(granted);
      }
    } finally {
      this.draining = false;
    }
  }

  solve(
    task: PowWorkerTask,
    algorithm: 'sha384' | 'sha256',
    loadModule: () => Promise<WebAssembly.Module | undefined>,
    timeoutMs: number,
    signal?: AbortSignal,
  ): Promise<string> {
    if (signal?.aborted) {
      return Promise.reject(abortReason(signal));
    }
    const effectiveTimeoutMs = task.timeoutMs !== undefined ? Math.min(timeoutMs, task.timeoutMs) : timeoutMs;
    if (!Number.isFinite(effectiveTimeoutMs) || effectiveTimeoutMs <= 0) {
      return Promise.reject(new Error('The security challenge timed out'));
    }
    const deadline = this.now() + effectiveTimeoutMs;
    const seededSet = algorithm === 'sha256' ? this.seededSha256Workers : this.seededSha384Workers;

    return new Promise<string>((resolve, reject) => {
      let settled = false;
      let heldPermits = 0;
      let queueEntry: QueuedPowTask | null = null;
      let workers: (PowWorkerLike | null)[] = [];
      let workerState = new Uint8Array(0);
      let remaining = 0;

      const detachWorkerHandlers = (w: PowWorkerLike) => {
        w.onmessage = null;
        w.onerror = null;
        if ('onmessageerror' in w) w.onmessageerror = null;
      };

      const removeFromQueue = () => {
        if (!queueEntry) return;
        const idx = this.waitQueue.indexOf(queueEntry);
        if (idx >= 0) this.waitQueue.splice(idx, 1);
        queueEntry = null;
      };

      const finish = (nonce: string | null, reusableIdx: number, failure?: unknown) => {
        if (settled) return;
        settled = true;
        this.cancelTimeout(deadlineTimer);
        signal?.removeEventListener('abort', onAbort);
        removeFromQueue();
        for (let i = 0; i < workers.length; i++) {
          const w = workers[i];
          if (!w || workerState[i] !== 1) continue;
          workers[i] = null;
          const keep = i === reusableIdx;
          workerState[i] = keep ? 2 : 3;
          detachWorkerHandlers(w);
          // Return already-idle healthy workers to pool; immediately terminate still-crunching or unhealthy siblings.
          if (keep) this.releaseIdleWorker(w);
          else safeTerminate(w);
        }
        if (nonce !== null) resolve(nonce);
        else reject(failure ?? new Error('The security challenge could not be solved'));
        const permitsToRelease = heldPermits;
        heldPermits = 0;
        if (permitsToRelease > 0) this.releasePermits(permitsToRelease);
      };

      const releaseSingleWorker = (idx: number, reusable: boolean) => {
        if (workerState[idx] !== 1) return;
        const w = workers[idx];
        workers[idx] = null;
        workerState[idx] = reusable ? 2 : 3;
        if (w) {
          detachWorkerHandlers(w);
          if (reusable) this.releaseIdleWorker(w);
          else safeTerminate(w);
        }
        if (heldPermits > 0) {
          heldPermits--;
          this.releasePermits(1);
        }
      };

      const onAbort = () => finish(null, -1, signal ? abortReason(signal) : new Error('Aborted'));
      const onTimeout = () => finish(null, -1, new Error('The security challenge timed out'));
      const deadlineTimer = this.scheduleTimeout(onTimeout, effectiveTimeoutMs);

      if (signal) {
        signal.addEventListener('abort', onAbort, { once: true });
        if (signal.aborted) {
          onAbort();
          return;
        }
      }

      const launch = (granted: number, sharedModule: WebAssembly.Module | undefined) => {
        queueEntry = null;
        heldPermits = granted;
        if (settled) {
          const toRelease = heldPermits;
          heldPermits = 0;
          if (toRelease > 0) this.releasePermits(toRelease);
          return;
        }
        if (signal?.aborted) {
          onAbort();
          return;
        }
        const remainingMs = deadline - this.now();
        if (remainingMs <= 0) {
          onTimeout();
          return;
        }
        workers = new Array<PowWorkerLike | null>(granted).fill(null);
        workerState = new Uint8Array(granted);
        remaining = granted;
        const stride = granted * POW_WORKER_CHUNK;
        const workerTimeoutMs = Math.max(1, Math.ceil(remainingMs));

        for (let i = 0; i < granted; i++) {
          if (settled) return;
          try {
            const worker = this.acquireWorker();
            workers[i] = worker;
            workerState[i] = 1;
            const idx = i;
            const onWorkerError = () => {
              if (settled || workerState[idx] !== 1) return;
              remaining--;
              if (remaining === 0) finish(null, -1);
              else releaseSingleWorker(idx, false);
            };
            worker.onmessage = (event: MessageEvent<unknown>) => {
              if (settled || workerState[idx] !== 1) return;
              const value = event.data;
              if (typeof value === 'string' && /^[0-9]{1,10}$/.test(value)) {
                finish(value, idx);
                return;
              }
              const healthy = value === null;
              remaining--;
              if (remaining === 0) finish(null, healthy ? idx : -1);
              else releaseSingleWorker(idx, healthy);
            };
            worker.onerror = onWorkerError;
            if ('onmessageerror' in worker) worker.onmessageerror = onWorkerError;
            const attachModule = sharedModule !== undefined && !seededSet.has(worker);
            if (attachModule) seededSet.add(worker);
            const baseMsg = { ...task, algorithm, timeoutMs: workerTimeoutMs };
            const msg = granted === 1
              ? (attachModule ? { ...baseMsg, wasmModule: sharedModule } : baseMsg)
              : (attachModule
                ? { ...baseMsg, startNonce: idx * POW_WORKER_CHUNK, stride, wasmModule: sharedModule }
                : { ...baseMsg, startNonce: idx * POW_WORKER_CHUNK, stride });
            worker.postMessage(msg);
          } catch (error) {
            finish(null, -1, error);
            return;
          }
        }
      };

      const onModuleLoaded = (sharedModule: WebAssembly.Module | undefined) => {
        if (settled) return;
        if (signal?.aborted) {
          onAbort();
          return;
        }
        if (deadline - this.now() <= 0) {
          onTimeout();
          return;
        }
        const budget = this.activeBudget();
        const desired = desiredPowWorkerCount(task, budget);
        const available = budget - this.activeWorkers;
        if (this.waitQueue.length === 0 && available > 0) {
          const granted = Math.min(desired, available);
          this.activeWorkers += granted;
          if (this.activeWorkers > this.peakActiveWorkers) {
            this.peakActiveWorkers = this.activeWorkers;
          }
          launch(granted, sharedModule);
          return;
        }
        if (this.waitQueue.length >= this.maxQueueLength) {
          finish(null, -1, new Error('The security challenge queue is full'));
          return;
        }
        queueEntry = {
          desired,
          deadline,
          isSettled: () => settled,
          isAborted: () => Boolean(signal?.aborted),
          onAbort,
          onTimeout,
          start: (granted: number) => launch(granted, sharedModule),
        };
        this.waitQueue.push(queueEntry);
      };

      const onModuleFailed = (error: unknown) => {
        if (settled) return;
        finish(null, -1, error);
      };

      // Always compile Wasm ONCE on caller side and structured-clone the compiled WebAssembly.Module
      // to unseeded workers (keeps pow.worker.ts ~3 KB with zero duplicated embedded Wasm bytes!).
      let modulePromise: Promise<WebAssembly.Module | undefined>;
      try {
        modulePromise = loadModule();
      } catch (error) {
        onModuleFailed(error);
        return;
      }
      modulePromise.then(onModuleLoaded, onModuleFailed);
    });
  }
}

export function createPowScheduler(options: PowSchedulerOptions): PowWorkerScheduler {
  return new PowWorkerScheduler(options);
}
