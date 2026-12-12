// Node 24+ uses the same TypeScript contract sources as the Vite build.
// Run once per checkout, or alternate with another trusted checkout on the same CPU.
import assert from 'node:assert/strict'
import { resolve } from 'node:path'
import { pathToFileURL } from 'node:url'
import { parseArgs } from 'node:util'
import { performance } from 'node:perf_hooks'

const { values } = parseArgs({ options: { baseline: { type: 'string' } } })

async function codec(root) {
  const aeds = await import(new URL('aeds.ts', root))
  if (aeds.readFrame) {
    const { prepareAedsCrc } = await import(new URL('aeds-crc.ts', root))
    console.log('Wasm ready', await prepareAedsCrc())
    return aeds
  }
  const { collectBounded } = await import(new URL('bounded-stream.ts', root))
  const { WireHeader, WireLimits } = await import(new URL('wire.generated.ts', root))
  const limit = WireHeader.HeaderSize + WireLimits.MaxPayloadBytes
  return {
    ...aeds,
    async readFrame(stream) {
      return aeds.decodeFrame(await collectBounded(stream, limit, 'AEDS byte limit', { allowLargerBacking: true }))
    },
  }
}

const current = await codec(new URL('../../web/contracts/', import.meta.url))
const codecs = [current]
if (values.baseline) {
  codecs.unshift(await codec(pathToFileURL(resolve(values.baseline, 'web/contracts') + '/')))
}
const { FrameType } = await import('../../web/contracts/wire.generated.ts')
console.log('Median microseconds per frame, payload bytes, chunk bytes (0 for contiguous),',
  values.baseline ? 'baseline, current' : 'current')
for (const length of [1536, 16384, 65536, 262144, 1048576, 4194304]) {
  const payload = new Uint8Array(length)
  for (let i = 0; i < length; i++) payload[i] = (i * 29 + (i >>> 7)) & 255
  const encoded = current.encodeFrame(FrameType.ArticleDetail, payload)
  for (const c of codecs) assert.deepEqual(c.encodeFrame(FrameType.ArticleDetail, payload), encoded)
  for (const size of [0, 65536, 4096]) {
    if (size === 4096 && length < size) continue
    const chunks = []
    if (size) {
      // Real stream chunks can have independent backing. Prepare them outside the timed loop.
      for (let i = 0; i < encoded.length; i += size) chunks.push(encoded.slice(i, i + size))
    }
    const source = {
      start(controller) {
        for (const chunk of chunks) controller.enqueue(chunk)
        controller.close()
      },
    }
    const iterations = Math.max(8, Math.min(4096, Math.round(12 * 1024 * 1024 / length)))
    const samples = codecs.map(() => [])
    for (let round = 0; round < 11; round++) {
      for (let step = 0; step < codecs.length; step++) {
        const index = (step + round) % codecs.length
        const c = codecs[index]
        let frame
        const start = performance.now()
        for (let j = 0; j < iterations; j++) {
          frame = size ? await c.readFrame(new ReadableStream(source)) : c.decodeFrame(encoded)
        }
        const us = (performance.now() - start) * 1000 / iterations
        if (round >= 2) samples[index].push(us)
        assert.equal(frame.type, FrameType.ArticleDetail)
        assert.deepEqual(frame.payload, payload)
      }
    }
    console.log(length, size, ...samples.map(times => times.sort((a, b) => a - b)[4].toFixed(2)))
  }
}
