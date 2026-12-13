import assert from 'node:assert/strict'
import { expect, test } from '@playwright/test'
import {
  createPowScheduler,
  MAX_ACTIVE_POW_WORKERS,
  type PowWorkerLike,
} from '../../web/contracts/pow-scheduler'

class FakeClock {
  nowMs = 0
  private nextId = 1
  private timers = new Map<number, { at: number; cb: () => void }>()

  readonly now = (): number => this.nowMs

  readonly setTimeout = (cb: () => void, ms: number): number => {
    const id = this.nextId++
    this.timers.set(id, { at: this.nowMs + Math.max(0, ms), cb })
    return id
  }

  readonly clearTimeout = (handle: unknown): void => {
    if (typeof handle === 'number') this.timers.delete(handle)
  }

  advanceBy(ms: number): void {
    const target = this.nowMs + Math.max(0, ms)
    while (true) {
      let nextId: number | null = null
      let nextAt = Infinity
      for (const [id, entry] of this.timers.entries()) {
        if (entry.at <= target && entry.at < nextAt) {
          nextAt = entry.at
          nextId = id
        }
      }
      if (nextId === null) break
      const entry = this.timers.get(nextId)!
      this.timers.delete(nextId)
      this.nowMs = entry.at
      entry.cb()
    }
    this.nowMs = target
  }

  pendingTimerCount(): number {
    return this.timers.size
  }
}

async function flushMicrotasks(rounds = 6): Promise<void> {
  for (let i = 0; i < rounds; i++) {
    await Promise.resolve()
  }
}

interface PostedRecord {
  message: Record<string, unknown>
  at: number
}

class MockPowWorker implements PowWorkerLike {
  onmessage: ((event: MessageEvent<unknown>) => unknown) | null = null
  onerror: ((event: ErrorEvent) => unknown) | null = null
  onmessageerror: ((event: MessageEvent<unknown>) => unknown) | null = null
  terminated = false
  terminateCount = 0
  readonly posted: PostedRecord[] = []
  private readonly clock: FakeClock
  private readonly onPost?: (worker: MockPowWorker, msg: Record<string, unknown>) => void
  private readonly onTerminate?: (worker: MockPowWorker) => void

  constructor(
    clock: FakeClock,
    onPost?: (worker: MockPowWorker, msg: Record<string, unknown>) => void,
    onTerminate?: (worker: MockPowWorker) => void,
  ) {
    this.clock = clock
    this.onPost = onPost
    this.onTerminate = onTerminate
  }

  postMessage(message: unknown): void {
    const msg = message as Record<string, unknown>
    this.posted.push({ message: msg, at: this.clock.nowMs })
    this.onPost?.(this, msg)
  }

  terminate(): void {
    this.terminateCount++
    if (!this.terminated) {
      this.terminated = true
      this.onTerminate?.(this)
    }
  }

  emitMessage(data: unknown): void {
    this.onmessage?.({ data } as MessageEvent<unknown>)
  }

  emitError(error: unknown = new Error('worker failed')): void {
    this.onerror?.(error as ErrorEvent)
  }

  emitMessageError(error: unknown = new Error('messageerror')): void {
    this.onmessageerror?.(error as MessageEvent<unknown>)
  }
}

function deferred<T>() {
  let resolve!: (value: T) => void
  let reject!: (reason?: unknown) => void
  const promise = new Promise<T>((res, rej) => {
    resolve = res
    reject = rej
  })
  return { promise, resolve, reject }
}

test('shares a bounded per-page active worker budget across SHA-384 and SHA-256 while keeping idle retention separate', async () => {
  const clock = new FakeClock()
  let liveWorkers = 0
  let peakLiveWorkers = 0
  const created: MockPowWorker[] = []
  const sha384Workers: MockPowWorker[] = []
  const sha256Workers: MockPowWorker[] = []

  const scheduler = createPowScheduler({
    getHardwareConcurrency: () => 8,
    maxIdleWorkers: 2,
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
    createWorker: () => {
      const w = new MockPowWorker(
        clock,
        (worker, msg) => {
          if (msg.algorithm === 'sha384') sha384Workers.push(worker)
          if (msg.algorithm === 'sha256') sha256Workers.push(worker)
        },
        () => {
          liveWorkers--
        },
      )
      liveWorkers++
      if (liveWorkers > peakLiveWorkers) peakLiveWorkers = liveWorkers
      created.push(w)
      return w
    },
  })

  try {
    const fakeSha384Mod = { tag: 'sha384-mod' } as unknown as WebAssembly.Module
    const fakeSha256Mod = { tag: 'sha256-mod' } as unknown as WebAssembly.Module

    const p1 = scheduler.solve(
      { salt: 'a'.repeat(32), clientNonce: 'b'.repeat(32), difficulty: 14 },
      'sha384',
      () => Promise.resolve(fakeSha384Mod),
      1_000,
    )
    const p2 = scheduler.solve(
      { prefix: 'p:', suffix: '', difficulty: 14, algorithm: 'sha256' },
      'sha256',
      () => Promise.resolve(fakeSha256Mod),
      1_000,
    )

    await flushMicrotasks()
    assert.equal(scheduler.snapshot().activeBudget, 7)
    assert.equal(scheduler.snapshot().activeWorkers, 7)
    assert.equal(scheduler.snapshot().queuedTasks, 1)
    assert.equal(peakLiveWorkers, 7)
    assert.equal(sha384Workers.length, 7)
    assert.equal(sha256Workers.length, 0)

    clock.advanceBy(25)
    // All 7 SHA-384 workers finish cleanly (worker 0 finds proof; others are terminated as still-crunching)
    sha384Workers[0].emitMessage('42')
    assert.equal(await p1, '42')
    await flushMicrotasks()

    // SHA-256 immediately dequeues at t = 25 ms, reuses the 1 returned idle worker + creates 6 more -> peak active stays 7
    assert.equal(scheduler.snapshot().queuedTasks, 0)
    assert.equal(scheduler.snapshot().activeWorkers, 7)
    assert.equal(scheduler.snapshot().peakActiveWorkers, 7)
    assert.equal(peakLiveWorkers, 7)
    assert.equal(sha256Workers.length, 7)
    assert.equal(sha256Workers[0].posted[sha256Workers[0].posted.length - 1].at, 25)
    assert.equal(sha256Workers[0].posted[sha256Workers[0].posted.length - 1].message.timeoutMs, 975)

    // Finish 4 workers with null, then worker 4 finds proof -> 5 healthy workers try to enter idle pool capped at 2
    sha256Workers[0].emitMessage(null)
    sha256Workers[1].emitMessage(null)
    sha256Workers[2].emitMessage(null)
    sha256Workers[3].emitMessage(null)
    sha256Workers[4].emitMessage('99')
    assert.equal(await p2, '99')

    assert.equal(scheduler.snapshot().activeWorkers, 0)
    assert.equal(scheduler.snapshot().idleWorkers, 2)
    assert.equal(liveWorkers, 2)
  } finally {
    scheduler.dispose()
  }
})

test('enforces strict FIFO fairness and bounded queue overflow', async () => {
  const clock = new FakeClock()
  const startedOrder: string[] = []
  const byTag = new Map<string, MockPowWorker[]>()

  const scheduler = createPowScheduler({
    getHardwareConcurrency: () => 8,
    maxQueueLength: 2,
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
    createWorker: () => new MockPowWorker(clock, (worker, msg) => {
      const tag = String(msg.prefix)
      if (!byTag.has(tag)) {
        byTag.set(tag, [])
        startedOrder.push(tag)
      }
      byTag.get(tag)!.push(worker)
    }),
  })

  try {
    const load = () => Promise.resolve(undefined)
    // Task 1 takes all 7 permits
    const p1 = scheduler.solve({ prefix: 't1:', suffix: '', difficulty: 14 }, 'sha256', load, 5_000)
    // Task 2 (multi-core) queues at position 0
    const p2 = scheduler.solve({ prefix: 't2:', suffix: '', difficulty: 14, maxNonces: 131_072 }, 'sha256', load, 5_000)
    // Task 3 (small 1-worker) queues at position 1; cannot jump ahead of Task 2
    const p3 = scheduler.solve({ prefix: 't3:', suffix: '', difficulty: 10 }, 'sha256', load, 5_000)
    // Task 4 exceeds maxQueueLength=2 -> rejects immediately
    const p4 = scheduler.solve({ prefix: 't4:', suffix: '', difficulty: 10 }, 'sha256', load, 5_000)

    await assert.rejects(p4, /The security challenge queue is full/)
    await flushMicrotasks()
    assert.deepEqual(startedOrder, ['t1:'])
    assert.equal(scheduler.snapshot().queuedTasks, 2)

    // Release Task 1 -> all 7 permits free -> work-conserving FIFO starts Task 2 (4 workers) AND Task 3 (1 worker)
    byTag.get('t1:')![0].emitMessage('1')
    assert.equal(await p1, '1')
    await flushMicrotasks()

    assert.deepEqual(startedOrder, ['t1:', 't2:', 't3:'])
    assert.equal(byTag.get('t2:')!.length, 4)
    assert.equal(byTag.get('t3:')!.length, 1)
    assert.equal(scheduler.snapshot().activeWorkers, 5)
    assert.equal(scheduler.snapshot().queuedTasks, 0)

    byTag.get('t2:')![0].emitMessage('2')
    byTag.get('t3:')![0].emitMessage('3')
    assert.equal(await p2, '2')
    assert.equal(await p3, '3')
    assert.equal(scheduler.snapshot().activeWorkers, 0)
  } finally {
    scheduler.dispose()
  }
})

test('applies one monotonic deadline across Wasm loading, queueing and computation without cancelling shared compilation', async () => {
  const clock = new FakeClock()
  let createdWorkers = 0
  const postedWorkers: MockPowWorker[] = []

  const scheduler = createPowScheduler({
    getHardwareConcurrency: () => 8,
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
    createWorker: () => {
      createdWorkers++
      return new MockPowWorker(clock, w => postedWorkers.push(w))
    },
  })

  try {
    // 1. Loader delayed 50 ms with 10 ms timeout settles promptly at t = 10 ms, and late completion starts 0 workers
    const delayed = deferred<WebAssembly.Module | undefined>()
    let settledCount = 0
    let rejectedAt = -1
    const pTimeout = scheduler.solve(
      { prefix: 'slow:', suffix: '', difficulty: 14 },
      'sha384',
      () => delayed.promise,
      10,
    ).then(
      () => { settledCount++ },
      err => {
        settledCount++
        rejectedAt = clock.nowMs
        return err as Error
      },
    )

    clock.advanceBy(10)
    const timeoutErr = await pTimeout
    assert.ok(timeoutErr instanceof Error)
    assert.equal(timeoutErr.message, 'The security challenge timed out')
    assert.equal(rejectedAt, 10)
    assert.equal(createdWorkers, 0)

    // Late resolution at t = 50 ms must not start workers or settle twice
    clock.advanceBy(40)
    delayed.resolve({ tag: 'late-mod' } as unknown as WebAssembly.Module)
    await flushMicrotasks()
    assert.equal(settledCount, 1)
    assert.equal(createdWorkers, 0)
    assert.equal(scheduler.snapshot().activeWorkers, 0)

    // 2. Never-resolving loader still times out at exact deadline
    const never = deferred<WebAssembly.Module | undefined>()
    const tNeverStart = clock.nowMs
    const pNever = scheduler.solve(
      { prefix: 'never:', suffix: '', difficulty: 12 },
      'sha384',
      () => never.promise,
      15,
    )
    clock.advanceBy(15)
    await assert.rejects(pNever, /The security challenge timed out/)
    assert.equal(clock.nowMs - tNeverStart, 15)
    assert.equal(createdWorkers, 0)

    // 3. Abort during shared Wasm loading rejects Caller A promptly without cancelling Caller B's shared compilation
    const sharedCompilation = deferred<WebAssembly.Module | undefined>()
    const sharedMod = { tag: 'shared-compiled' } as unknown as WebAssembly.Module
    let loaderInvocations = 0
    const sharedLoader = () => {
      loaderInvocations++
      return sharedCompilation.promise
    }
    const acA = new AbortController()
    const pA = scheduler.solve(
      { prefix: 'a:', suffix: '', difficulty: 12 },
      'sha384',
      sharedLoader,
      1_000,
      acA.signal,
    )
    const pB = scheduler.solve(
      { prefix: 'b:', suffix: '', difficulty: 12 },
      'sha384',
      sharedLoader,
      1_000,
    )

    clock.advanceBy(5)
    acA.abort(new Error('caller-a-cancelled'))
    await assert.rejects(pA, /caller-a-cancelled/)
    assert.equal(createdWorkers, 0)

    clock.advanceBy(20)
    sharedCompilation.resolve(sharedMod)
    await flushMicrotasks()
    assert.equal(loaderInvocations, 2)
    assert.equal(createdWorkers, 1)
    assert.equal(postedWorkers.length, 1)
    assert.equal(postedWorkers[0].posted[0].message.prefix, 'b:')
    assert.equal(postedWorkers[0].posted[0].message.wasmModule, sharedMod)
    assert.equal(postedWorkers[0].posted[0].message.timeoutMs, 975)

    postedWorkers[0].emitMessage('77')
    assert.equal(await pB, '77')
    assert.equal(scheduler.snapshot().activeWorkers, 0)
  } finally {
    scheduler.dispose()
  }
})

test('cancels and times out queued tasks promptly without consuming permits', async () => {
  const clock = new FakeClock()
  const postedByPrefix = new Map<string, MockPowWorker[]>()

  const scheduler = createPowScheduler({
    getHardwareConcurrency: () => 1,
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
    createWorker: () => new MockPowWorker(clock, (w, msg) => {
      const k = String(msg.prefix)
      if (!postedByPrefix.has(k)) postedByPrefix.set(k, [])
      postedByPrefix.get(k)!.push(w)
    }),
  })

  try {
    const load = () => Promise.resolve(undefined)
    const pRun = scheduler.solve({ prefix: 'run:', suffix: '', difficulty: 14 }, 'sha384', load, 1_000)
    const acQueued = new AbortController()
    const pAbortQueued = scheduler.solve({ prefix: 'abort:', suffix: '', difficulty: 14 }, 'sha384', load, 1_000, acQueued.signal)
    const pTimeoutQueued = scheduler.solve({ prefix: 'timeout:', suffix: '', difficulty: 14 }, 'sha384', load, 30)
    const pNext = scheduler.solve({ prefix: 'next:', suffix: '', difficulty: 14 }, 'sha384', load, 1_000)

    await flushMicrotasks()
    assert.equal(scheduler.snapshot().activeBudget, 1)
    assert.equal(scheduler.snapshot().activeWorkers, 1)
    assert.equal(scheduler.snapshot().queuedTasks, 3)

    // Abort queued task at t = 10 ms
    clock.advanceBy(10)
    acQueued.abort(new Error('queued-aborted'))
    await assert.rejects(pAbortQueued, /queued-aborted/)
    assert.equal(scheduler.snapshot().queuedTasks, 2)

    // Expire timed-out queued task at t = 30 ms
    clock.advanceBy(20)
    await assert.rejects(pTimeoutQueued, /The security challenge timed out/)
    assert.equal(scheduler.snapshot().queuedTasks, 1)

    // Complete running task -> pNext immediately receives the single permit
    postedByPrefix.get('run:')![0].emitMessage('10')
    assert.equal(await pRun, '10')
    await flushMicrotasks()

    assert.equal(postedByPrefix.has('abort:'), false)
    assert.equal(postedByPrefix.has('timeout:'), false)
    assert.equal(postedByPrefix.get('next:')!.length, 1)
    assert.equal(postedByPrefix.get('next:')![0].posted[postedByPrefix.get('next:')![0].posted.length - 1].message.timeoutMs, 970)

    postedByPrefix.get('next:')![0].emitMessage('20')
    assert.equal(await pNext, '20')
    assert.equal(scheduler.snapshot().activeWorkers, 0)
  } finally {
    scheduler.dispose()
  }
})

test('releases permits and discards unhealthy workers on construction, postMessage, onerror, abort and timeout failures', async () => {
  const clock = new FakeClock()
  let constructCalls = 0
  let failConstructOn = -1
  let failPostOn = -1
  const created: MockPowWorker[] = []

  const scheduler = createPowScheduler({
    getHardwareConcurrency: () => 4, // activeBudget = 3
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
    createWorker: () => {
      constructCalls++
      if (constructCalls === failConstructOn) {
        throw new Error('worker construction failed')
      }
      const id = constructCalls
      const w = new MockPowWorker(clock, () => {
        if (id === failPostOn) {
          throw new Error('postMessage clone failure')
        }
      })
      created.push(w)
      return w
    },
  })

  try {
    const load = () => Promise.resolve(undefined)

    // 1. Construction failure on 2nd of 3 workers -> terminates 1st worker, releases all 3 permits
    failConstructOn = 2
    await assert.rejects(
      scheduler.solve({ prefix: 'ctor:', suffix: '', difficulty: 14 }, 'sha384', load, 500),
      /worker construction failed/,
    )
    failConstructOn = -1
    assert.equal(created[0].terminated, true)
    assert.equal(scheduler.snapshot().activeWorkers, 0)
    assert.equal(scheduler.snapshot().idleWorkers, 0)

    // 2. postMessage failure on 2nd of 3 workers -> terminates workers 1 and 2, releases all 3 permits
    failPostOn = constructCalls + 2
    await assert.rejects(
      scheduler.solve({ prefix: 'post:', suffix: '', difficulty: 14 }, 'sha384', load, 500),
      /postMessage clone failure/,
    )
    failPostOn = -1
    assert.equal(created[created.length - 1].terminated, true)
    assert.equal(created[created.length - 2].terminated, true)
    assert.equal(scheduler.snapshot().activeWorkers, 0)
    assert.equal(scheduler.snapshot().idleWorkers, 0)

    // 3. Worker onerror discards unhealthy worker and releases its permit; next solve gets fresh healthy worker
    const errSolve = scheduler.solve({ prefix: 'err:', suffix: '', difficulty: 12 }, 'sha384', load, 500)
    await flushMicrotasks()
    const badWorker = created[created.length - 1]
    badWorker.emitError(new Error('crash'))
    await assert.rejects(errSolve, /The security challenge could not be solved/)
    assert.equal(badWorker.terminated, true)
    assert.equal(scheduler.snapshot().activeWorkers, 0)
    assert.equal(scheduler.snapshot().idleWorkers, 0)

    // 4. Worker onmessageerror also discards unhealthy worker and releases permit
    const msgErrSolve = scheduler.solve({ prefix: 'msgerr:', suffix: '', difficulty: 12 }, 'sha384', load, 500)
    await flushMicrotasks()
    const badWorker2 = created[created.length - 1]
    badWorker2.emitMessageError(new Error('deserialization error'))
    await assert.rejects(msgErrSolve, /The security challenge could not be solved/)
    assert.equal(badWorker2.terminated, true)
    assert.equal(scheduler.snapshot().activeWorkers, 0)
    assert.equal(scheduler.snapshot().idleWorkers, 0)

    // 5. Running abort terminates busy workers and releases permits
    const ac = new AbortController()
    const abortSolve = scheduler.solve({ prefix: 'run-abort:', suffix: '', difficulty: 14 }, 'sha384', load, 500, ac.signal)
    await flushMicrotasks()
    assert.equal(scheduler.snapshot().activeWorkers, 3)
    ac.abort(new Error('user-cancel'))
    await assert.rejects(abortSolve, /user-cancel/)
    assert.equal(scheduler.snapshot().activeWorkers, 0)
    assert.equal(scheduler.snapshot().idleWorkers, 0)

    // 6. Running timeout terminates busy workers and releases permits
    const timeoutSolve = scheduler.solve({ prefix: 'run-timeout:', suffix: '', difficulty: 14 }, 'sha384', load, 50)
    await flushMicrotasks()
    assert.equal(scheduler.snapshot().activeWorkers, 3)
    clock.advanceBy(50)
    await assert.rejects(timeoutSolve, /The security challenge timed out/)
    assert.equal(scheduler.snapshot().activeWorkers, 0)

    // 7. Next solve succeeds cleanly on fresh healthy workers
    const okSolve = scheduler.solve({ prefix: 'ok:', suffix: '', difficulty: 12 }, 'sha384', load, 500)
    await flushMicrotasks()
    const healthyWorker = created[created.length - 1]
    assert.notEqual(healthyWorker, badWorker)
    assert.notEqual(healthyWorker, badWorker2)
    healthyWorker.emitMessage('314')
    assert.equal(await okSolve, '314')
    assert.equal(scheduler.snapshot().activeWorkers, 0)
    assert.equal(scheduler.snapshot().idleWorkers, 1)
  } finally {
    scheduler.dispose()
  }
})

test('partitions nonce ranges by actual granted concurrency and reuses compiled Wasm modules per algorithm', async () => {
  const clock = new FakeClock()
  const messagesByPrefix = new Map<string, Record<string, unknown>[]>()
  const workersByPrefix = new Map<string, MockPowWorker[]>()
  const created: MockPowWorker[] = []

  const scheduler = createPowScheduler({
    getHardwareConcurrency: () => 8, // activeBudget = 7
    now: clock.now,
    setTimeout: clock.setTimeout,
    clearTimeout: clock.clearTimeout,
    createWorker: () => {
      const w = new MockPowWorker(clock, (worker, msg) => {
        const key = String(msg.prefix)
        if (!messagesByPrefix.has(key)) {
          messagesByPrefix.set(key, [])
          workersByPrefix.set(key, [])
        }
        messagesByPrefix.get(key)!.push(msg)
        workersByPrefix.get(key)!.push(worker)
      })
      created.push(w)
      return w
    },
  })

  try {
    const mod384 = { alg: 'sha384' } as unknown as WebAssembly.Module
    const mod256 = { alg: 'sha256' } as unknown as WebAssembly.Module

    // Task A uses 4 workers (maxNonces = 131_072 = 4 * 32_768)
    const pA = scheduler.solve(
      { prefix: 'A:', suffix: '', difficulty: 14, maxNonces: 131_072 },
      'sha384',
      () => Promise.resolve(mod384),
      5_000,
    )
    // Task B wants 7 workers (maxNonces = 262_144), but only 3 permits remain -> granted = 3!
    const pB = scheduler.solve(
      { prefix: 'B:', suffix: '', difficulty: 14, maxNonces: 262_144 },
      'sha256',
      () => Promise.resolve(mod256),
      5_000,
    )
    await flushMicrotasks()

    assert.equal(scheduler.snapshot().activeWorkers, 7)
    const bMsgs = messagesByPrefix.get('B:')!
    assert.equal(bMsgs.length, 3)
    assert.deepEqual(
      bMsgs.map(m => ({ startNonce: m.startNonce, stride: m.stride, maxNonces: m.maxNonces })),
      [
        { startNonce: 0, stride: 3 * 32_768, maxNonces: 262_144 },
        { startNonce: 32_768, stride: 3 * 32_768, maxNonces: 262_144 },
        { startNonce: 65_536, stride: 3 * 32_768, maxNonces: 262_144 },
      ],
    )
    // Verify disjoint full coverage of [0, 262_144) in 32_768-nonce chunks
    const coveredChunks: number[] = []
    for (const m of bMsgs) {
      for (let start = m.startNonce as number; start < (m.maxNonces as number); start += m.stride as number) {
        coveredChunks.push(start)
      }
    }
    coveredChunks.sort((x, y) => x - y)
    assert.deepEqual(coveredChunks, [0, 32_768, 65_536, 98_304, 131_072, 163_840, 196_608, 229_376])

    workersByPrefix.get('A:')![0].emitMessage('11')
    workersByPrefix.get('B:')![0].emitMessage('22')
    assert.equal(await pA, '11')
    assert.equal(await pB, '22')
    assert.equal(scheduler.snapshot().idleWorkers, 2)

    // Verify compiled-module reuse on the pooled worker:
    // First single-worker sha256 reuses worker from B (already seeded with mod256) -> wasmModule omitted!
    const pReuse256 = scheduler.solve(
      { prefix: 'reuse256:', suffix: '', difficulty: 12 },
      'sha256',
      () => Promise.resolve(mod256),
      5_000,
    )
    await flushMicrotasks()
    const reuse256Msg = messagesByPrefix.get('reuse256:')![0]
    assert.equal('wasmModule' in reuse256Msg, false)
    const pooledWorker = workersByPrefix.get('reuse256:')![0]
    pooledWorker.emitMessage('33')
    assert.equal(await pReuse256, '33')

    // Next sha384 solve reuses that same pooled worker -> seeds mod384 once, then omits on subsequent sha384 solve!
    const pSeed384 = scheduler.solve(
      { prefix: 'seed384:', suffix: '', difficulty: 12 },
      'sha384',
      () => Promise.resolve(mod384),
      5_000,
    )
    await flushMicrotasks()
    assert.equal(workersByPrefix.get('seed384:')![0], pooledWorker)
    assert.equal(messagesByPrefix.get('seed384:')![0].wasmModule, mod384)
    pooledWorker.emitMessage('44')
    assert.equal(await pSeed384, '44')

    const pReuse384 = scheduler.solve(
      { prefix: 'reuse384:', suffix: '', difficulty: 12 },
      'sha384',
      () => Promise.resolve(mod384),
      5_000,
    )
    await flushMicrotasks()
    assert.equal(workersByPrefix.get('reuse384:')![0], pooledWorker)
    assert.equal('wasmModule' in messagesByPrefix.get('reuse384:')![0], false)
    pooledWorker.emitMessage('55')
    assert.equal(await pReuse384, '55')
  } finally {
    scheduler.dispose()
  }
})

test('real browser scoped PoW proof submission succeeds with bounded active workers', async ({ page, baseURL }) => {
  if (!baseURL) throw new Error('baseURL is required for real browser PoW verification')
  const context = page.context()
  await context.addCookies([{ name: 'fsus_locale', value: 'en', url: baseURL }])
  const authenticator = await context.newCDPSession(page)
  await authenticator.send('WebAuthn.enable')
  await authenticator.send('WebAuthn.addVirtualAuthenticator', {
    options: {
      protocol: 'ctap2',
      transport: 'internal',
      hasResidentKey: true,
      hasUserVerification: true,
      isUserVerified: true,
      automaticPresenceSimulation: true,
    },
  })

  await page.addInitScript(() => {
    const NativeWorker = window.Worker
    const stats = { created: 0, live: 0, peak: 0 }
    const closed = new WeakSet<Worker>()
    ;(window as unknown as { __powWorkerStats?: typeof stats }).__powWorkerStats = stats
    const TrackedWorker = function (this: unknown, scriptURL: string | URL, options?: WorkerOptions) {
      const worker = new NativeWorker(scriptURL, options)
      stats.created++
      stats.live++
      if (stats.live > stats.peak) stats.peak = stats.live
      const origTerminate = worker.terminate.bind(worker)
      worker.terminate = () => {
        if (!closed.has(worker)) {
          closed.add(worker)
          stats.live = Math.max(0, stats.live - 1)
        }
        origTerminate()
      }
      return worker
    }
    window.Worker = TrackedWorker as unknown as typeof Worker
  })

  const pageErrors: string[] = []
  page.on('pageerror', err => pageErrors.push(err.message))

  await page.goto('/register')
  await page.getByText('I have read and agree to the guidelines.', { exact: true }).click()

  const powChallengeResp = page.waitForResponse(r => new URL(r.url()).pathname === '/api/v2/identity/reader-registration/pow.aeds')
  const beginResp = page.waitForResponse(r => new URL(r.url()).pathname === '/api/v2/identity/reader-registration/begin.aeds')
  const completeResp = page.waitForResponse(r => new URL(r.url()).pathname === '/api/v2/identity/reader-registration/complete.aeds')

  await page.getByRole('button', { name: 'Create Passkey', exact: true }).click()

  const challenge = await powChallengeResp
  expect(challenge.status()).toBe(200)
  const begin = await beginResp
  expect(begin.status()).toBe(200)
  const beginHeaders = await begin.request().allHeaders()
  expect(beginHeaders['x-fsus-pow-proof']).toBeTruthy()
  expect((await completeResp).status()).toBe(200)
  await expect(page.getByText(/Your reader account and Passkey have been created/)).toBeVisible()

  const browserStats = await page.evaluate(() => {
    const hw = Number.isFinite(navigator.hardwareConcurrency) && navigator.hardwareConcurrency >= 1
      ? Math.floor(navigator.hardwareConcurrency)
      : 2
    const stats = (window as unknown as { __powWorkerStats?: { created: number; live: number; peak: number } }).__powWorkerStats
    return { hw, stats }
  })
  const expectedBudget = Math.min(Math.max(1, browserStats.hw - 1), MAX_ACTIVE_POW_WORKERS)
  expect(browserStats.stats).toBeTruthy()
  expect(browserStats.stats!.created).toBeGreaterThanOrEqual(1)
  expect(browserStats.stats!.peak).toBeLessThanOrEqual(expectedBudget)
  expect(pageErrors).toEqual([])
})
