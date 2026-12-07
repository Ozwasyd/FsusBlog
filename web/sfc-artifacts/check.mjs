import assert from 'node:assert/strict'
import { createHash } from 'node:crypto'
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises'
import { tmpdir } from 'node:os'
import { resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { buildArtifacts } from './build.mjs'

const registry = fileURLToPath(new URL('./examples/registry.json', import.meta.url))
const cases = JSON.parse(await readFile(registry, 'utf8'))
const root = await mkdtemp(resolve(tmpdir(), 'fsus-sfc-check-'))
const first = resolve(root, 'first')
const second = resolve(root, 'second')

try {
  const manifests = await buildArtifacts({ registry, outDir: first })
  assert.deepEqual(await buildArtifacts({ registry, outDir: second }), manifests)

  for (const { files, version, ...manifest } of manifests) {
    const entry = manifest.entry
    const sha = input => createHash('sha256').update(input).digest('hex')
    assert.equal(sha(JSON.stringify({ ...manifest, files })), version)
    for (const [name, digest] of Object.entries(files)) {
      const bytes = await readFile(resolve(first, name))
      assert.equal(sha(bytes), digest, name)
      assert.deepEqual(await readFile(resolve(second, name)), bytes, name)
    }
    const html = await readFile(resolve(first, manifest.html), 'utf8')
    if (entry === 'reading') {
      assert.match(html, /Archive &lt; &amp;/)
      assert.match(html, /<!--fsus-slot:title-->/)
      assert.match(html, /<!--fsus-slot:body-->/)
      assert.equal(manifest.client, null)
      assert.ok(!Object.keys(files).some(name => name.endsWith('.js')))
    }
    if (entry === 'counter') {
      const [, scope] = html.match(/(data-v-[a-f0-9]+)/)
      const css = await readFile(resolve(first, manifest.styles[0]), 'utf8')
      const client = await readFile(resolve(first, manifest.client), 'utf8')
      assert.ok(css.includes(scope))
      assert.ok(client.includes(scope))
      assert.match(html, />2<\/button>/)
    }
    if (entry === 'browser') {
      assert.match(html, /Browser controls require JavaScript/)
      assert.ok(manifest.client)
    }
  }

  const invalid = resolve(root, 'invalid.json')
  async function rejects(entry, error) {
    await writeFile(invalid, JSON.stringify({ schema: 1, entries: { invalid: entry } }))
    await assert.rejects(buildArtifacts({ registry: invalid, outDir: first }), error)
  }
  await assert.rejects(buildArtifacts({ registry, outDir: first, entry: 'unregistered' }), /Unregistered entry/)
  await rejects({ ...cases.entries.reading, mode: 'automatic' }, /Unsupported render mode/)
  await rejects({ ...cases.entries.reading, source: '../missing.ts' }, /web-root-relative/)
  await rejects({ ...cases.entries.reading, slots: { absent: 'text' } }, /slot "absent" requires one/)
  await rejects({ ...cases.entries.reading, props: {} }, /Missing required prop/)
  await rejects({
    ...cases.entries.reading,
    source: 'sfc-artifacts/examples/DuplicateSlot.vue',
    props: {},
    slots: { title: 'text' },
  }, /found 2 valid/)
  console.log('Verified three render modes, reproducible files, paired CSS scope, and invalid registrations.')
} finally {
  await rm(root, { recursive: true, force: true })
}
