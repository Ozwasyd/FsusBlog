import { readFile } from 'node:fs/promises'
import { createRequire } from 'node:module'
import { join, resolve } from 'node:path'
import { expect, test } from '@playwright/test'

const sourceRoot = resolve(__dirname, '../../web/src')
const compiler = createRequire(join(sourceRoot, 'Web/package.json'))('typescript') as typeof import('typescript')
const origin = 'http://127.0.0.1:53773'

type StorageFixture = Pick<typeof import('../../web/src/Web/src/wideSearchStorage.ts'), 'withWideSearchStorage'> &
  Pick<typeof import('../../web/src/Web/src/searchStorageDatabase.ts'), 'minimumPageBytes' | 'open' | 'pageStore'>

test('wide search packs ordered windows and keeps v1 pages usable', async ({ page }) => {
  const pageErrors: string[] = []
  page.on('pageerror', error => pageErrors.push(error.message))
  // Keep the production module graph and IndexedDB behavior, with no test entry in the app bundle.
  await page.route(`${origin}/**`, async route => {
    const path = new URL(route.request().url()).pathname
    if (path === '/') {
      return route.fulfill({
        contentType: 'text/html',
        body: `<!doctype html><script type="module">
          import { withWideSearchStorage } from '/Web/src/wideSearchStorage.ts'
          import { minimumPageBytes, open, pageStore } from '/Web/src/searchStorageDatabase.ts'
          globalThis.storageFixture = { withWideSearchStorage, minimumPageBytes, open, pageStore }
        </script>`,
      })
    }
    if (!/^\/(?:Web\/src|Contracts)\/[\w.-]+\.ts$/.test(path)) return route.abort()
    const file = join(sourceRoot, path.slice(1))
    const source = await readFile(file, 'utf8')
    const { outputText } = compiler.transpileModule(source, {
      fileName: file,
      compilerOptions: { target: compiler.ScriptTarget.ES2022, module: compiler.ModuleKind.ESNext },
    })
    return route.fulfill({ contentType: 'text/javascript', body: outputText })
  })
  await page.goto(origin)

  const result = await page.evaluate(async () => {
    const { withWideSearchStorage, minimumPageBytes, open, pageStore } =
      (globalThis as typeof globalThis & { storageFixture: StorageFixture }).storageFixture
    const dbName = 'fsusblog-v2-wide-search-v1'
    const signal = new AbortController().signal
    const pageCount = 9
    const legacyId = '00000000-0000-4000-8000-000000000001'
    const wrongId = '00000000-0000-4000-8000-000000000000'
    const identity = (generation: number, digest: string) =>
      ({ generation: String(generation), digest: digest.repeat(64), pageCount, byteCount: pageCount * minimumPageBytes })
    const oldIdentity = identity(1, 'a')
    const packedIdentity = identity(2, 'b')
    const replacementIdentity = identity(3, 'c')
    const legacyState = {
      ...oldIdentity, owner: legacyId, status: 'sealed', writtenPages: pageCount, writtenBytes: oldIdentity.byteCount,
    }
    const legacyBytes = (number: number) => new Uint8Array(minimumPageBytes).fill(number)
    const packedBytes = (number: number) => new Uint8Array(minimumPageBytes).fill(number + 32)
    const parts = Array.from({ length: pageCount }, (_, i) =>
      ({ number: i + 1, offset: i * minimumPageBytes, length: minimumPageBytes }))
    const windows = [parts.slice(0, 8), parts.slice(8)].map(parts => ({ parts, length: parts.length * minimumPageBytes }))
    const [first, last] = windows
    const packedWindowKey = ['packed-window', 1]

    async function rejection(promise: Promise<unknown>) {
      try {
        await promise
        return null
      } catch (error) {
        if (!(error instanceof Error)) throw error
        return { name: error.name, message: error.message }
      }
    }

    async function inspect<T>(mode: IDBTransactionMode,
      work: (metadata: IDBObjectStore, pages: IDBObjectStore) => () => T) {
      const db = await open(dbName, signal, () => new Error('Fixture database is blocked'))
      try {
        const tx = db.transaction(['metadata', pageStore], mode)
        const finished = work(tx.objectStore('metadata'), tx.objectStore(pageStore))
        return await new Promise<T>((resolve, reject) => {
          tx.oncomplete = () => resolve(finished())
          tx.onabort = () => reject(tx.error)
        })
      } finally {
        db.close()
      }
    }

    await inspect('readwrite', (metadata, pages) => {
      metadata.add(legacyState, 'corpus')
      for (const part of parts)
        pages.add({ owner: legacyId, length: part.length, body: legacyBytes(part.number).buffer }, part.number)
      return () => undefined
    })
    return withWideSearchStorage(signal, async storage => {
      const legacy = await storage.select(oldIdentity, windows.length)
      if (!legacy) throw new Error('Expected an existing v1 storage owner')
      const legacyOrder = (await storage.readWindow(legacy, first, [parts[2], parts[0], parts[1]], signal))
        .map(bytes => Array.from(bytes))

      // Abort a native legacy request before its success handler can publish any pages.
      const cancel = new AbortController()
      const originalGet = IDBObjectStore.prototype.get
      IDBObjectStore.prototype.get = function (key) {
        const request = originalGet.call(this, key)
        if (this.name === pageStore) request.addEventListener('success', () => {
          cancel.abort(new DOMException('Fixture canceled the page window', 'AbortError'))
        }, { once: true })
        return request
      }
      let canceled: Awaited<ReturnType<typeof rejection>>
      try {
        canceled = await rejection(storage.readWindow(legacy, first, [parts[0], parts[1]], cancel.signal))
      } finally {
        IDBObjectStore.prototype.get = originalGet
      }

      const packed = await storage.begin(packedIdentity, windows.length)
      await storage.append(packed, first, first.parts.map(part => packedBytes(part.number)))
      const incomplete = await rejection(storage.seal(packed))
      const loadingSelection = await storage.select(packedIdentity, windows.length)
      const loadingRead = await rejection(storage.readWindow(packed, first, [parts[0]], signal))
      await storage.append(packed, last, last.parts.map(part => packedBytes(part.number)))
      await storage.seal(packed)
      const packedSelection = await storage.select(packedIdentity, windows.length)
      const packedOrder = (await storage.readWindow(packed, first, [parts[2], parts[0], parts[1]], signal))
        .map(bytes => Array.from(bytes))
      const [legacyCoexists] = await storage.readWindow(legacy, last, last.parts, signal)

      const packedCancel = new AbortController()
      const packedAbortReason = new DOMException('Fixture canceled Blob materialization', 'AbortError')
      let materializationStarted!: () => void
      let releaseMaterialization!: () => void
      const started = new Promise<void>(resolve => { materializationStarted = resolve })
      const hold = new Promise<void>(resolve => { releaseMaterialization = resolve })
      const nativeArrayBuffer = Blob.prototype.arrayBuffer
      Blob.prototype.arrayBuffer = function () {
        const body = nativeArrayBuffer.call(this)
        materializationStarted()
        return body.then(async bytes => {
          await hold
          return bytes
        })
      }
      let exactPackedAbort = false
      let canceledPacked: Awaited<ReturnType<typeof rejection>>
      try {
        const outcome = rejection(storage.readWindow(packed, last, last.parts, packedCancel.signal).catch(error => {
          exactPackedAbort = error === packedAbortReason
          throw error
        }))
        if (!await Promise.race([started.then(() => true), outcome.then(() => false)]))
          throw new Error('Expected a pending packed read')
        packedCancel.abort(packedAbortReason)
        releaseMaterialization()
        canceledPacked = await outcome
      } finally {
        releaseMaterialization()
        Blob.prototype.arrayBuffer = nativeArrayBuffer
      }
      const ownerAfterPackedCancel = await storage.select(packedIdentity, windows.length)

      const materialized: number[] = []
      const modes: IDBTransactionMode[] = []
      const originalArrayBuffer = Blob.prototype.arrayBuffer
      const originalTransaction = IDBDatabase.prototype.transaction
      Blob.prototype.arrayBuffer = function () {
        materialized.push(this.size)
        return originalArrayBuffer.call(this)
      }
      IDBDatabase.prototype.transaction = function (stores, mode, options) {
        const tx = originalTransaction.call(this, stores, mode, options)
        modes.push(tx.mode)
        return tx
      }
      let singleton: { bytes: number[]; backingBytes: number; offset: number; modes: IDBTransactionMode[] }
      let wrongOwner: Awaited<ReturnType<typeof rejection>>
      let wrongBlob: Awaited<ReturnType<typeof rejection>>
      try {
        const [body] = await storage.readWindow(packed, first, [parts[1]], signal)
        singleton = { bytes: Array.from(body), backingBytes: body.buffer.byteLength, offset: body.byteOffset, modes: [...modes] }
        wrongOwner = await rejection(storage.readWindow({ owner: wrongId, layout: 'packed' }, first, [parts[1]], signal))
        const row = await inspect('readonly', metadata => {
          const request = metadata.get(packedWindowKey)
          return () => request.result
        })
        if (!(row?.body instanceof Blob)) throw new Error('Expected a stored Blob')
        await inspect('readwrite', metadata => {
          metadata.put({ ...row, body: row.body.slice(0, row.body.size - 1) }, packedWindowKey)
          return () => undefined
        })
        wrongBlob = await rejection(storage.readWindow(packed, first, [parts[1]], signal))
      } finally {
        Blob.prototype.arrayBuffer = originalArrayBuffer
        IDBDatabase.prototype.transaction = originalTransaction
      }

      const replacement = await storage.begin(replacementIdentity, windows.length)
      const staleRead = await rejection(storage.readWindow(packed, first, [parts[0]], signal))
      const staleSeal = await rejection(storage.seal(packed))
      const staleAppend = await rejection(storage.append(packed, first, first.parts.map(part => packedBytes(part.number))))
      await storage.discard(packed)
      for (const window of windows) await storage.append(replacement, window, window.parts.map(part => packedBytes(part.number)))
      await storage.seal(replacement)
      const replacementSelection = await storage.select(replacementIdentity, windows.length)
      const [replacementBody] = await storage.readWindow(replacement, last, last.parts, signal)
      await storage.discard(replacement)
      const afterDiscard = await storage.select(oldIdentity, windows.length)
      const legacyAfter = []
      for (const window of windows) {
        const bodies = await storage.readWindow(legacy, window, window.parts, signal)
        legacyAfter.push(...bodies.map(body => Array.from(body)))
      }
      const raw = await inspect('readonly', (metadata, pages) => {
        const state = metadata.get('corpus')
        const keys = metadata.getAllKeys()
        const rows = pages.count()
        return () => ({ state: state.result, keys: keys.result, rows: rows.result })
      })

      const wrongLegacy = await rejection(storage.readWindow({ owner: wrongId, layout: 'pages' }, first, [parts[1]], signal))
      await inspect('readwrite', (_, pages) => {
        pages.put({ owner: legacyId, length: minimumPageBytes + 1, body: new Uint8Array(minimumPageBytes + 1).buffer }, 2)
        return () => undefined
      })
      const wrongLegacyLength = await rejection(storage.readWindow(legacy, first, [parts[1]], signal))
      await inspect('readwrite', (_, pages) => {
        pages.delete(2)
        return () => undefined
      })
      const missing = await rejection(storage.readWindow(legacy, first, [parts[1]], signal))
      return {
        minimumPageBytes, legacyState, legacy, legacyOrder, canceled, incomplete, loadingSelection, loadingRead,
        packed, packedSelection, packedOrder, canceledPacked, exactPackedAbort, ownerAfterPackedCancel,
        legacyCoexists: Array.from(legacyCoexists), singleton, materialized,
        wrongOwner, wrongBlob, staleRead, staleSeal, staleAppend, replacement, replacementSelection, replacementBody: Array.from(replacementBody),
        afterDiscard, legacyAfter, raw, wrongLegacy, wrongLegacyLength, missing,
      }
    })
  })

  const bytes = (number: number) => Array<number>(result.minimumPageBytes).fill(number)
  const error = (message: string) => ({ name: 'ProtocolError', message })
  const ownerChanged = error('Wide search storage owner changed')
  expect(result.legacy).toEqual({ owner: result.legacyState.owner, layout: 'pages' })
  expect(result.legacyOrder).toEqual([bytes(3), bytes(1), bytes(2)])
  expect(result.canceled).toEqual({ name: 'AbortError', message: 'Fixture canceled the page window' })
  expect(result.incomplete).toEqual(error('Wide search storage is incomplete'))
  expect(result.loadingSelection).toBeUndefined()
  expect(result.loadingRead).toEqual(ownerChanged)
  expect(result.packedSelection).toEqual(result.packed)
  expect(result.packed.layout).toBe('packed')
  expect(result.packedOrder).toEqual([bytes(35), bytes(33), bytes(34)])
  expect(result.canceledPacked).toEqual({ name: 'AbortError', message: 'Fixture canceled Blob materialization' })
  expect(result.exactPackedAbort).toBe(true)
  expect(result.ownerAfterPackedCancel).toEqual(result.packed)
  expect(result.singleton).toEqual({ bytes: bytes(34), backingBytes: result.minimumPageBytes, offset: 0, modes: ['readonly'] })
  expect(result.materialized).toEqual([result.minimumPageBytes])
  expect(result.wrongOwner).toEqual(ownerChanged)
  expect(result.wrongBlob).toEqual(error('Invalid wide search packed window byte count'))
  expect(result.staleRead).toEqual(ownerChanged)
  expect(result.staleSeal).toEqual(ownerChanged)
  expect(result.staleAppend).toEqual(ownerChanged)
  expect(result.replacement.owner).not.toBe(result.packed.owner)
  expect(result.replacementSelection).toEqual(result.replacement)
  expect(result.replacementBody).toEqual(bytes(41))
  expect(result.legacyCoexists).toEqual(bytes(9))
  expect(result.afterDiscard).toEqual(result.legacy)
  expect(result.legacyAfter).toEqual(Array.from({ length: 9 }, (_, index) => bytes(index + 1)))
  expect(result.raw).toEqual({ state: result.legacyState, keys: ['corpus'], rows: 9 })
  expect(result.wrongLegacy).toEqual(ownerChanged)
  expect(result.wrongLegacyLength).toEqual(error('Invalid wide search page byte count'))
  expect(result.missing).toEqual(error('Wide search stored page is unavailable'))
  expect(pageErrors).toEqual([])
})
