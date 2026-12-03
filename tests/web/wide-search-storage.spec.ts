import { readFile } from 'node:fs/promises'
import { createRequire } from 'node:module'
import { join, resolve } from 'node:path'
import { expect, test } from '@playwright/test'

const sourceRoot = resolve(__dirname, '../../web/src')
const compiler = createRequire(join(sourceRoot, 'Web/package.json'))('typescript') as typeof import('typescript')
const origin = 'http://127.0.0.1:53773'

type StorageFixture = Pick<typeof import('../../web/src/Web/src/wideSearchStorage.ts'), 'withWideSearchStorage'> &
  Pick<typeof import('../../web/src/Web/src/searchStorageDatabase.ts'), 'minimumPageBytes' | 'open' | 'pageStore'>

test('wide search reads an ordered page window in one transaction and rejects invalid members', async ({ page }) => {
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
    const identity = { generation: '1', digest: 'a'.repeat(64), pageCount: 3, byteCount: 3 * minimumPageBytes }
    const bytes = (number: number) => new Uint8Array(minimumPageBytes).fill(number)
    const parts = (...numbers: number[]) => numbers.map(number => ({ number, length: minimumPageBytes }))

    async function rejection(promise: Promise<unknown>) {
      try {
        await promise
        return null
      } catch (error) {
        if (!(error instanceof Error)) throw error
        return { name: error.name, message: error.message }
      }
    }

    async function mutatePage(change: (store: IDBObjectStore) => void) {
      const db = await open(dbName, signal, () => new Error('Fixture database is blocked'))
      try {
        await new Promise<void>((resolve, reject) => {
          const tx = db.transaction(pageStore, 'readwrite')
          tx.oncomplete = () => resolve()
          tx.onabort = () => reject(tx.error)
          change(tx.objectStore(pageStore))
        })
      } finally {
        db.close()
      }
    }

    return withWideSearchStorage(signal, async storage => {
      const owner = await storage.begin(identity)
      for (let number = 1; number <= identity.pageCount; number++)
        await storage.append(owner, number, bytes(number))
      await storage.seal(owner)
      const direct = Array.from(await storage.read(owner, 2))

      const modes: IDBTransactionMode[] = []
      const originalTransaction = IDBDatabase.prototype.transaction
      IDBDatabase.prototype.transaction = function (storeNames, mode, options) {
        const tx = originalTransaction.call(this, storeNames, mode, options)
        modes.push(tx.mode)
        return tx
      }
      let pages: number[][]
      try {
        pages = (await storage.readWindow(owner, parts(3, 1, 2), signal)).map(body => Array.from(body))
      } finally {
        IDBDatabase.prototype.transaction = originalTransaction
      }

      const wrongOwner = await rejection(storage.readWindow('00000000-0000-4000-8000-000000000000', parts(1, 2), signal))

      // Abort a live request before its production success handler can publish any pages.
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
        canceled = await rejection(storage.readWindow(owner, parts(3, 1, 2), cancel.signal))
      } finally {
        IDBObjectStore.prototype.get = originalGet
      }
      const recovered = Array.from(await storage.read(owner, 1))

      const mismatched = parts(1, 2)
      mismatched[1].length += 1
      const wrongLength = await rejection(storage.readWindow(owner, mismatched, signal))
      await mutatePage(store => store.put({ owner, length: minimumPageBytes + 1, body: bytes(2).buffer }, 2))
      const malformed = await rejection(storage.readWindow(owner, parts(3, 2, 1), signal))
      await mutatePage(store => store.delete(2))
      const missing = await rejection(storage.readWindow(owner, parts(1, 2, 3), signal))
      return { minimumPageBytes, direct, modes, pages, wrongOwner, canceled, recovered, wrongLength, malformed, missing }
    })
  })

  const expected = (number: number) => Array<number>(result.minimumPageBytes).fill(number)
  expect(result.modes).toEqual(['readonly'])
  expect(result.pages).toEqual([expected(3), expected(1), expected(2)])
  expect(result.direct).toEqual(expected(2))
  expect(result.recovered).toEqual(expected(1))
  expect(result.wrongOwner).toEqual({ name: 'ProtocolError', message: 'Wide search storage owner changed' })
  expect(result.canceled).toEqual({ name: 'AbortError', message: 'Fixture canceled the page window' })
  expect(result.wrongLength).toEqual({ name: 'ProtocolError', message: 'Invalid wide search page byte count' })
  const unavailable = { name: 'ProtocolError', message: 'Wide search stored page is unavailable' }
  expect(result.malformed).toEqual(unavailable)
  expect(result.missing).toEqual(unavailable)
})
