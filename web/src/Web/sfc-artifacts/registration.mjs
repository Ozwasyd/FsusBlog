import { readFile, realpath } from 'node:fs/promises'
import { relative, resolve, sep } from 'node:path'

const namePattern = /^[a-z][a-z0-9-]*$/
const propNamePattern = /^[a-zA-Z_][a-zA-Z_0-9]*$/
const modes = new Set(['static', 'hydrate', 'client'])

function jsonType(value) {
  if (value === null) return 'null'
  if (Array.isArray(value)) return 'array'
  return typeof value
}

function object(value, field) {
  if (jsonType(value) !== 'object') throw new Error(`${field} must be an object`)
  return value
}

function fields(value, allowed, field) {
  for (const key of Object.keys(object(value, field))) {
    if (!allowed.includes(key)) throw new Error(`Unknown field ${field}.${key}`)
  }
}

async function sourcePath(root, source, extension) {
  if (typeof source !== 'string' || !source.endsWith(extension) || source.startsWith('/') || source.includes('\\')) {
    throw new Error(`source must be a web-root-relative ${extension} file`)
  }
  const file = await realpath(resolve(root, source))
  const within = relative(root, file)
  if (within === '..' || within.startsWith(`..${sep}`)) throw new Error('source resolves outside the web root')
  return file
}

async function readEntry(root, entry, value) {
  fields(value, ['source', 'mode', 'props', 'slots', 'fallback', 'enhancement', 'deferred'], entry)
  const { mode, fallback } = value
  if (!modes.has(mode)) throw new Error(`Unsupported render mode ${String(mode)}`)
  if (mode === 'client' ? typeof fallback !== 'string' || !fallback.trim() : fallback !== undefined) {
    throw new Error('fallback is required in client mode and reserved for that mode')
  }
  const slots = object(value.slots ?? {}, 'slots')
  for (const [name, type] of Object.entries(slots)) {
    if (!namePattern.test(name) || mode !== 'static' || !['text', 'trusted-html'].includes(type)) {
      throw new Error(`Invalid server slot "${name}". Use text or trusted-html in static mode`)
    }
  }
  const props = Object.fromEntries(Object.entries(object(value.props ?? {}, 'props')).map(([name, spec]) => {
    fields(spec, ['type', 'value'], `props.${name}`)
    if (!propNamePattern.test(name) || !Object.hasOwn(spec, 'value') || spec.type !== jsonType(spec.value) ||
        (spec.type === 'number' && !Number.isFinite(spec.value))) {
      throw new Error(`Invalid value or type for props.${name}`)
    }
    return [name, spec.value]
  }))
  const scripts = {}
  for (const field of ['enhancement', 'deferred']) {
    if (!Object.hasOwn(value, field)) continue
    if (mode !== 'static') throw new Error(`${field} is reserved for static entries`)
    scripts[field] = await sourcePath(root, value[field], '.ts')
  }
  if (scripts.deferred && !scripts.enhancement) throw new Error('deferred requires an enhancement')
  return { entry, source: await sourcePath(root, value.source, '.vue'), mode, props, slots, fallback, ...scripts }
}

export async function readRegistry(root, path, selected) {
  const registry = JSON.parse(await readFile(path, 'utf8'))
  fields(registry, ['schema', 'entries'], 'registry')
  if (registry.schema !== 1) throw new Error('Expected registry schema 1')
  const entries = object(registry.entries, 'entries')
  if (selected && !Object.hasOwn(entries, selected)) throw new Error(`Unregistered entry "${selected}"`)
  const names = selected ? [selected] : Object.keys(entries).sort()
  if (!names.length) throw new Error('Registry has no entries')
  const registrations = []
  for (const entry of names) {
    if (!namePattern.test(entry)) throw new Error(`Invalid entry name "${entry}"`)
    try {
      registrations.push(await readEntry(root, entry, entries[entry]))
    } catch (cause) {
      throw new Error(`${entry}: ${cause.message}`, { cause })
    }
  }
  return registrations
}
