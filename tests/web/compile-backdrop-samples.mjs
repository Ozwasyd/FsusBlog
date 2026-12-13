import { compileBackdropSource } from '../../web/src/authoring/backdrop/compiler.ts'
import { BACKDROP_SAMPLE_ARTICLES } from './backdrop-samples.ts'

const out = BACKDROP_SAMPLE_ARTICLES.map(sample => {
  const result = compileBackdropSource(sample.source, { deadlineMs: 250 })
  if (!result.ok) {
    throw new Error(`Sample ${sample.slug} failed to compile: ${result.error.code}: ${result.error.message}`)
  }
  return {
    slug: sample.slug,
    title: sample.title,
    body: sample.body,
    sourceJson: JSON.stringify(sample.source),
    bakedBase64: Buffer.from(result.bakedPack).toString('base64'),
    byteLength: result.stats.byteLength,
    pathCount: result.stats.pathCount,
    subpathCount: result.stats.subpathCount,
    cubicCount: result.stats.cubicCount,
    elapsedMs: Number(result.stats.elapsedMs.toFixed(2)),
  }
})

process.stdout.write(JSON.stringify(out))
