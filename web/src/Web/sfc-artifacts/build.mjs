import { createHash } from 'node:crypto'
import { mkdir, mkdtemp, readFile, realpath, rm, writeFile } from 'node:fs/promises'
import { tmpdir } from 'node:os'
import { dirname, resolve } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'
import vue from '@vitejs/plugin-vue'
import vueJsx from '@vitejs/plugin-vue-jsx'
import { parseFragment } from 'parse5'
import { build } from 'vite'
import { readRegistry } from './registration.mjs'

const webRoot = await realpath(fileURLToPath(new URL('../', import.meta.url)))
const entryId = 'virtual:fsus-sfc-entry'
const sha = bytes => createHash('sha256').update(bytes).digest('hex')
const json = value => JSON.stringify(value).replaceAll('<', '\\u003c')
const escape = value => value.replace(/[&<>"']/g, character =>
  ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[character])

function entryModule(spec, target) {
  const setup = `
    import Component from ${json(spec.source)}
    import { createApp, createSSRApp, createStaticVNode, h } from 'vue'
    const props = JSON.parse(${json(JSON.stringify(spec.props))})
    const slots = Object.fromEntries(${json(Object.keys(spec.slots))}.map(name =>
      [name, () => createStaticVNode('<!--fsus-slot:' + name + '-->', 1)]))
    export const component = Component
  `
  if (target === 'ssr') return setup + `
    import { renderToString } from 'vue/server-renderer'
    export async function render() {
      const declared = Component.props ?? {}
      const names = Array.isArray(declared) ? declared : Object.keys(declared)
      for (const name of Object.keys(props)) {
        if (!names.includes(name)) throw new Error('Undeclared Vue prop "' + name + '"')
      }
      if (!Array.isArray(declared)) for (const [name, spec] of Object.entries(declared)) {
        if (!spec) continue
        if (!Object.hasOwn(props, name)) {
          if (spec.required) throw new Error('Missing required prop "' + name + '"')
          continue
        }
        const value = props[name]
        const types = [spec.type ?? spec].flat()
        const checks = new Map([
          [String, value => typeof value === 'string'],
          [Number, value => typeof value === 'number'],
          [Boolean, value => typeof value === 'boolean'],
          [Array, Array.isArray],
          [Object, value => value !== null && typeof value === 'object' && !Array.isArray(value)],
          [null, value => value === null],
        ])
        if (value == null && !spec.required) continue
        if (types.every(type => checks.has(type)) && !types.some(type => checks.get(type)(value))) {
          throw new Error('Unexpected JSON type for Vue prop "' + name + '"')
        }
      }
      const context = {}
      const app = createSSRApp({ render: () => h(Component, props, slots) })
      app.config.warnHandler = message => { throw new Error(message) }
      const html = await renderToString(app, context)
      if (Object.keys(context.teleports ?? {}).length) throw new Error('SSR teleports are unsupported')
      return html
    }
  `
  if (spec.mode === 'static') return setup
  return setup + `
    const mounted = new WeakMap()
    export function activate(host) {
      if (mounted.has(host)) return mounted.get(host)
      const app = ${spec.mode === 'hydrate' ? 'createSSRApp' : 'createApp'}({ render: () => h(Component, props) })
      app.mount(host)
      const dispose = () => { app.unmount(); mounted.delete(host) }
      mounted.set(host, dispose)
      return dispose
    }
  `
}

function virtualEntry(source) {
  return {
    name: 'fsus-sfc-entry',
    resolveId(id) { if (id === entryId) return '\0' + id },
    load(id) { if (id === '\0' + entryId) return source },
  }
}

async function bundle(spec, target) {
  const ssr = target === 'ssr'
  const standalone = spec[target]
  const plugins = () => [vue({ isProduction: false, features: { componentIdGenerator: 'filepath-source' } }), vueJsx()]
  const output = await build({
    root: webRoot,
    configFile: false,
    envFile: false,
    publicDir: false,
    logLevel: 'error',
    resolve: { dedupe: ['vue'] },
    plugins: [...plugins(), virtualEntry(entryModule(spec, target))],
    worker: {
      format: 'es',
      plugins,
      rollupOptions: { output: {
        entryFileNames: 'assets/sfc/[name]-[hash].js',
        chunkFileNames: 'assets/sfc/[name]-[hash].js',
        assetFileNames: 'assets/sfc/[name]-[hash][extname]',
      } },
    },
    define: ssr ? { 'process.env.NODE_ENV': '"development"' } : {},
    ssr: { noExternal: true },
    build: {
      ssr,
      write: false,
      ssrEmitAssets: true,
      assetsInlineLimit: 0,
      modulePreload: false,
      rollupOptions: {
        input: { [standalone ? `${spec.entry}-${target}` : spec.entry]: standalone ?? entryId },
        preserveEntrySignatures: 'strict',
        output: {
          inlineDynamicImports: Boolean(standalone),
          entryFileNames: ssr ? 'render.mjs' : 'assets/sfc/[name]-[hash].js',
          chunkFileNames: ssr ? 'chunks/[name]-[hash].mjs' : 'assets/sfc/[name]-[hash].js',
          assetFileNames: 'assets/sfc/[name]-[hash][extname]',
        },
      },
    },
  })
  return (Array.isArray(output) ? output : [output]).flatMap(result => result.output)
}

function validateFragment(html, slots) {
  const counts = new Map(Object.keys(slots).map(name => [name, 0]))
  const htmlNamespace = 'http://www.w3.org/1999/xhtml'
  const restricted = new Set(['template', 'script', 'style', 'noscript', 'textarea', 'title', 'select', 'option',
    'optgroup', 'table', 'tbody', 'thead', 'tfoot', 'tr', 'colgroup'])
  function visit(node, allowed) {
    if (node.nodeName === '#comment' && node.data.startsWith('fsus-slot:')) {
      const name = node.data.slice('fsus-slot:'.length)
      if (!allowed || !counts.has(name)) throw new Error(`Unexpected slot "${name}" in HTML fragment`)
      counts.set(name, counts.get(name) + 1)
    }
    if (node.nodeName === 'script' || node.nodeName === 'link' || node.nodeName === 'base') {
      throw new Error(`Unexpected <${node.nodeName}> in SSR fragment`)
    }
    for (const child of node.childNodes ?? []) {
      visit(child, allowed && !restricted.has(node.nodeName) && (!node.namespaceURI || node.namespaceURI === htmlNamespace))
    }
  }
  visit(parseFragment(html), true)
  for (const [name, count] of counts) {
    const serializedCount = html.split(`<!--fsus-slot:${name}-->`).length - 1
    if (count !== 1 || serializedCount !== 1) {
      throw new Error(`Server slot "${name}" requires one HTML child marker (found ${count} valid, ${serializedCount} total)`)
    }
  }
  if ((html.match(/<!--fsus-slot:/g)?.length ?? 0) !== counts.size) throw new Error('Unexpected server slot marker')
}

async function put(out, name, bytes) {
  const path = resolve(out, name)
  await mkdir(dirname(path), { recursive: true })
  await writeFile(path, bytes)
}

async function render(spec, files) {
  const directory = await mkdtemp(resolve(tmpdir(), 'fsus-sfc-'))
  try {
    for (const output of files) {
      if (output.type === 'chunk') await put(directory, output.fileName, output.code)
    }
    const { render } = await import(pathToFileURL(resolve(directory, 'render.mjs')).href)
    return await render()
  } finally {
    await rm(directory, { recursive: true, force: true })
  }
}

function assets(outputs) {
  return outputs.filter(output => output.type === 'asset')
    .map(output => [output.fileName, output.source])
}

async function scriptArtifact(spec, target, files) {
  if (!spec[target]) return
  const output = await bundle(spec, target)
  const script = output.find(file => file.type === 'chunk' && file.isEntry)
  const framework = /\/node_modules\/(?:vue\/|@vue\/|vue-router\/|@ozwasyd\/fsusui\/)/
  if (target === 'enhancement' &&
      (script.imports.length || script.dynamicImports.length || script.moduleIds.some(id => framework.test(id.replaceAll('\\', '/'))))) {
    throw new Error('The static enhancement must be self-contained and independent of Vue and FsusUI')
  }
  for (const [name, content] of assets(output)) files.set(name, content)
  files.set(script.fileName, script.code)
  return { script: script.fileName, styles: [...script.viteMetadata.importedCss] }
}

async function artifact(spec) {
  const browser = await bundle(spec, 'browser')
  const ssr = spec.mode === 'client' ? [] : await bundle(spec, 'ssr')
  const fragment = spec.mode === 'client' ? `<p>${escape(spec.fallback)}</p>` : await render(spec, ssr)
  validateFragment(fragment, spec.slots)
  const entry = browser.find(output => output.type === 'chunk' && output.isEntry)
  const html = `sfc/${spec.entry}/template.html`
  const files = new Map([[html, fragment], ...assets(browser)])
  for (const [name, content] of assets(ssr)) {
    if (!name.endsWith('.css') && !files.has(name)) files.set(name, content)
  }
  if (spec.mode !== 'static') {
    for (const output of browser) {
      if (output.type === 'chunk') files.set(output.fileName, output.code)
    }
  }
  const enhancement = await scriptArtifact(spec, 'enhancement', files)
  const deferred = await scriptArtifact(spec, 'deferred', files)
  const manifest = {
    schema: 1,
    entry: spec.entry,
    mode: spec.mode,
    html,
    styles: [...entry.viteMetadata.importedCss, ...(enhancement?.styles ?? [])],
    client: spec.mode === 'static' ? null : entry.fileName,
    slots: spec.slots,
    ...(enhancement && { enhancement: enhancement.script }),
    ...(deferred && { deferred }),
    files: Object.fromEntries([...files].sort(([a], [b]) => a < b ? -1 : a > b ? 1 : 0)
      .map(([name, bytes]) => [name, sha(bytes)])),
  }
  return { manifest: { ...manifest, version: sha(JSON.stringify(manifest)) }, files }
}

export async function buildArtifacts({ registry, outDir, entry }) {
  const registrations = await readRegistry(webRoot, registry, entry)
  const results = []
  for (const spec of registrations) {
    try {
      results.push(await artifact(spec))
    } catch (cause) {
      throw new Error(`SFC entry "${spec.entry}" (${spec.mode}): ${cause.message}. Check the registration and SSR compatibility`, { cause })
    }
  }
  // Build in memory first. Publish immutable assets before replacing their manifest.
  const out = resolve(outDir)
  for (const { manifest, files } of results) {
    for (const [name, contents] of files) {
      if (name.startsWith('assets/')) {
        const previous = await readFile(resolve(out, name)).catch(error => {
          if (error.code !== 'ENOENT') throw error
        })
        if (previous && sha(previous) !== sha(contents)) throw new Error(`Asset hash collision: ${name}`)
      }
      await put(out, name, contents)
    }
    await put(out, `sfc/${manifest.entry}/manifest.json`, JSON.stringify(manifest, null, 2) + '\n')
  }
  return results.map(result => result.manifest)
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  try {
    const [registry, outDir, entry, ...extra] = process.argv.slice(2)
    if (!registry || !outDir || extra.length) throw new Error('Usage: pnpm build:sfc <registry.json> <output-dir> [entry]')
    for (const manifest of await buildArtifacts({ registry, outDir, entry })) {
      console.log(`${manifest.entry} (${manifest.mode}) ${manifest.version}`)
    }
  } catch (error) {
    console.error(error.message)
    process.exitCode = 1
  }
}
