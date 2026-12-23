#!/usr/bin/env python3
"""Build or verify the freestanding wasm32 kernels:
  1. wasm/pq_wasm.cpp -> web/contracts/pq-crypto.wasm + web/contracts/pq-crypto.generated.ts
  2. wasm/backdrop_wasm.cpp + wasm/backdrop_kernel.hpp -> web/src/authoring/backdrop/backdrop-kernel.wasm + backdrop-kernel.generated.ts
"""
from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC_FILE = REPO_ROOT / "wasm" / "pq_wasm.cpp"
OUT_WASM_FILE = REPO_ROOT / "web" / "contracts" / "pq-crypto.wasm"
OUT_URL_MJS = REPO_ROOT / "web" / "contracts" / "pq-crypto.wasm-url.mjs"
OUT_URL_DMTS = REPO_ROOT / "web" / "contracts" / "pq-crypto.wasm-url.d.mts"
OUT_FILE = REPO_ROOT / "web" / "contracts" / "pq-crypto.generated.ts"
BACKDROP_SRC_FILES = (
    REPO_ROOT / "wasm" / "backdrop_wasm.cpp",
    REPO_ROOT / "wasm" / "backdrop_kernel.hpp",
)
BACKDROP_OUT_WASM_FILE = REPO_ROOT / "web" / "src" / "authoring" / "backdrop" / "backdrop-kernel.wasm"
BACKDROP_OUT_URL_MJS = REPO_ROOT / "web" / "src" / "authoring" / "backdrop" / "backdrop-kernel.wasm-url.mjs"
BACKDROP_OUT_URL_DMTS = REPO_ROOT / "web" / "src" / "authoring" / "backdrop" / "backdrop-kernel.wasm-url.d.mts"
BACKDROP_OUT_FILE = REPO_ROOT / "web" / "src" / "authoring" / "backdrop" / "backdrop-kernel.generated.ts"

PQ_URL_MJS_CONTENT = (
    "// GENERATED FILE — DO NOT HAND-EDIT.\n"
    "// Producer: python3 tools/build_wasm.py\n"
    "export const PQ_WASM_URL = new URL('./pq-crypto.wasm', import.meta.url);\n"
)
PQ_URL_DMTS_CONTENT = (
    "// GENERATED FILE — DO NOT HAND-EDIT.\n"
    "// Producer: python3 tools/build_wasm.py\n"
    "export declare const PQ_WASM_URL: URL;\n"
)
BACKDROP_URL_MJS_CONTENT = (
    "// GENERATED FILE — DO NOT HAND-EDIT.\n"
    "// Producer: python3 tools/build_wasm.py\n"
    "export const BACKDROP_WASM_URL = new URL('./backdrop-kernel.wasm', import.meta.url);\n"
)
BACKDROP_URL_DMTS_CONTENT = (
    "// GENERATED FILE — DO NOT HAND-EDIT.\n"
    "// Producer: python3 tools/build_wasm.py\n"
    "export declare const BACKDROP_WASM_URL: URL;\n"
)


def _find_tool(env_key: str, candidates: list[str]) -> str | None:
    env_v = os.environ.get(env_key)
    if env_v and pathlib.Path(env_v).exists():
        return env_v
    for cand in candidates:
        if "/" in cand:
            if pathlib.Path(cand).exists():
                return cand
        else:
            found = shutil.which(cand)
            if found:
                return found
    return None


def _sha384_hex(data: bytes) -> str:
    return hashlib.sha384(data).hexdigest()


def _sha384_files(paths: tuple[pathlib.Path, ...]) -> str:
    h = hashlib.sha384()
    for p in paths:
        h.update(p.name.encode("utf-8"))
        h.update(b"\0")
        h.update(p.read_bytes())
        h.update(b"\0")
    return h.hexdigest()


WASM_COMPILE_FLAGS: tuple[str, ...] = (
    "--target=wasm32",
    "-std=c++23",
    "-O3",
    "-flto",
    "-mbulk-memory",
    "-msimd128",
    "-msign-ext",
    "-mnontrapping-fptoint",
    "-mmutable-globals",
    "-nostdlib",
    "-fno-exceptions",
    "-fno-rtti",
    "-Wall",
    "-Wextra",
    "-Werror",
)


def find_wasm_clang() -> str | None:
    return _find_tool(
        "CLANGXX",
        [
            "/opt/homebrew/opt/llvm/bin/clang++",
            "/usr/local/opt/llvm/bin/clang++",
            "clang++-22",
            "clang++-21",
            "clang++-20",
            "clang++-19",
            "clang++",
        ],
    )


def wasm_source_files() -> tuple[pathlib.Path, ...]:
    return (SRC_FILE, BACKDROP_SRC_FILES[0])


def _compile_wasm_unit(src_file: pathlib.Path, initial_memory: int, stack_size: int = 131072) -> bytes:
    clang = find_wasm_clang()
    wasm_ld = _find_tool(
        "WASM_LD",
        [
            "/opt/homebrew/opt/llvm/bin/wasm-ld",
            "/usr/local/opt/llvm/bin/wasm-ld",
            "/opt/homebrew/bin/wasm-ld",
            "/usr/local/opt/llvm/bin/wasm-ld",
            "wasm-ld-22",
            "wasm-ld-21",
            "wasm-ld-20",
            "wasm-ld-19",
            "wasm-ld",
        ],
    )
    if not clang or not wasm_ld:
        raise RuntimeError(
            f"wasm32 toolchain not found (clang={clang!r}, wasm-ld={wasm_ld!r}). "
            f"Install LLVM clang++ and lld/wasm-ld to rebuild {src_file.name}."
        )

    with tempfile.TemporaryDirectory(prefix="fsus_wasm_") as td:
        out_wasm = pathlib.Path(td) / f"{src_file.stem}.wasm"
        cmd = [
            clang,
            *WASM_COMPILE_FLAGS,
            f"-fuse-ld={wasm_ld}",
            "-Wl,--no-entry",
            "-Wl,--export-dynamic",
            "-Wl,--strip-all",
            f"-Wl,-z,stack-size={stack_size}",
            f"-Wl,--initial-memory={initial_memory}",
            str(src_file),
            "-o",
            str(out_wasm),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"wasm32 compilation failed ({src_file.name}):\n{res.stderr}\n{res.stdout}")
        wasm_bytes = out_wasm.read_bytes()
        if not wasm_bytes.startswith(b"\x00asm\x01\x00\x00\x00"):
            raise RuntimeError("Compiled artifact does not start with valid WebAssembly v1 magic.")
        return wasm_bytes


def _compile_wasm() -> bytes:
    return _compile_wasm_unit(SRC_FILE, initial_memory=524288)


def _compile_backdrop_wasm() -> bytes:
    return _compile_wasm_unit(BACKDROP_SRC_FILES[0], initial_memory=3145728)


def _render_ts(source_sha384: str, wasm_bytes: bytes) -> str:
    binary_sha384 = _sha384_hex(wasm_bytes)
    return f"""// GENERATED FILE — DO NOT HAND-EDIT.
// Source: wasm/pq_wasm.cpp
// Binary: web/contracts/pq-crypto.wasm
// Producer: python3 tools/build_wasm.py

export const PQ_WASM_SOURCE_SHA384 = '{source_sha384}';
export const PQ_WASM_BINARY_SHA384 = '{binary_sha384}';
export const PQ_WASM_BYTE_LENGTH = {len(wasm_bytes)};

export const ML_DSA_65_SEED_BYTES = 32;
export const ML_DSA_65_PK_BYTES = 1952;
export const ML_DSA_65_SK_BYTES = 4032;
export const ML_DSA_65_SIG_BYTES = 3309;
export const SHA_384_BYTES = 48;

interface PqWasmExports {{
  readonly memory: WebAssembly.Memory;
  readonly pq_alloc_offset: () => number;
  readonly mldsa65_keygen_from_seed: (seedPtr: number, pkPtr: number, skPtr: number) => number;
  readonly mldsa65_wipe_sign_cache: () => void;
  readonly mldsa65_sign_from_seed: (
    seedPtr: number,
    msgPtr: number,
    msgLen: number,
    ctxPtr: number,
    ctxLen: number,
    rndPtr: number,
    sigPtr: number,
  ) => number;
  readonly mldsa65_sign_from_sk: (
    skPtr: number,
    msgPtr: number,
    msgLen: number,
    ctxPtr: number,
    ctxLen: number,
    rndPtr: number,
    sigPtr: number,
    externalDomainSep: number,
  ) => number;
  readonly mldsa65_verify: (
    pkPtr: number,
    msgPtr: number,
    msgLen: number,
    ctxPtr: number,
    ctxLen: number,
    sigPtr: number,
    externalDomainSep: number,
  ) => number;
  readonly sha384_once: (dataPtr: number, len: number, outPtr: number) => void;
  readonly sha384_pow_batch: (
    prefixPtr: number,
    prefixLen: number,
    suffixPtr: number,
    suffixLen: number,
    startNonce: number,
    count: number,
    difficulty: number,
  ) => number;
}}

interface PqWasmRuntime {{
  readonly exports: PqWasmExports;
  readonly baseOffset: number;
  mem: Uint8Array<ArrayBuffer>;
}}

let modulePromise: Promise<WebAssembly.Module> | null = null;
let runtimePromise: Promise<PqWasmRuntime> | null = null;
let cachedRuntime: PqWasmRuntime | null = null;

async function loadPqWasmModule(): Promise<WebAssembly.Module> {{
  if (typeof __dirname === 'string') {{
    const fsSpec = 'node:fs/promises';
    const pathSpec = 'node:path';
    const fsMod = (await import(/* @vite-ignore */ fsSpec)) as {{
      readFile: (path: string | URL) => Promise<Uint8Array<ArrayBuffer>>;
    }};
    const pathMod = (await import(/* @vite-ignore */ pathSpec)) as {{
      join: (...parts: string[]) => string;
    }};
    return WebAssembly.compile(await fsMod.readFile(pathMod.join(__dirname, 'pq-crypto.wasm')));
  }}
  const {{ PQ_WASM_URL: url }} = await import('./pq-crypto.wasm-url.mjs');
  if (url.protocol === 'file:') {{
    const fsSpec = 'node:fs/promises';
    const fsMod = (await import(/* @vite-ignore */ fsSpec)) as {{
      readFile: (path: URL) => Promise<Uint8Array<ArrayBuffer>>;
    }};
    return WebAssembly.compile(await fsMod.readFile(url));
  }}
  if (typeof WebAssembly.compileStreaming === 'function') {{
    try {{
      return await WebAssembly.compileStreaming(fetch(url));
    }} catch {{
      // Fallback when server omits application/wasm or under custom fetch mocks.
    }}
  }}
  const res = await fetch(url);
  if (!res.ok) throw new Error(`Failed to fetch PQC Wasm binary (${{res.status}})`);
  return WebAssembly.compile(await res.arrayBuffer());
}}

function syncMem(rt: PqWasmRuntime): Uint8Array<ArrayBuffer> {{
  const buf = rt.exports.memory.buffer as ArrayBuffer;
  if (rt.mem.buffer !== buf) rt.mem = new Uint8Array(buf);
  return rt.mem;
}}

function ensureCapacity(rt: PqWasmRuntime, neededBytes: number): Uint8Array<ArrayBuffer> {{
  let mem = syncMem(rt);
  const requiredEnd = rt.baseOffset + neededBytes;
  if (requiredEnd > mem.byteLength) {{
    const extraPages = Math.ceil((requiredEnd - mem.byteLength) / 65_536);
    rt.exports.memory.grow(extraPages);
    mem = syncMem(rt);
  }}
  return mem;
}}

export function getPqWasmModule(): Promise<WebAssembly.Module> {{
  if (!modulePromise) {{
    modulePromise = loadPqWasmModule();
  }}
  return modulePromise;
}}

export function initPqWasmFromModule(mod: WebAssembly.Module): Promise<void> {{
  if (!modulePromise) modulePromise = Promise.resolve(mod);
  if (!runtimePromise) {{
    runtimePromise = (async () => {{
      const instance = await WebAssembly.instantiate(mod, {{}});
      const exports = instance.exports as unknown as PqWasmExports;
      const baseOffset = exports.pq_alloc_offset() >>> 0;
      const rt: PqWasmRuntime = {{
        exports,
        baseOffset,
        mem: new Uint8Array(exports.memory.buffer as ArrayBuffer),
      }};
      cachedRuntime = rt;
      return rt;
    }})();
  }}
  return runtimePromise.then(() => undefined);
}}

async function getPqWasmRuntime(): Promise<PqWasmRuntime> {{
  if (cachedRuntime) return cachedRuntime;
  if (!runtimePromise) {{
    runtimePromise = (async () => {{
      const mod = await getPqWasmModule();
      const instance = await WebAssembly.instantiate(mod, {{}});
      const exports = instance.exports as unknown as PqWasmExports;
      const baseOffset = exports.pq_alloc_offset() >>> 0;
      const rt: PqWasmRuntime = {{
        exports,
        baseOffset,
        mem: new Uint8Array(exports.memory.buffer as ArrayBuffer),
      }};
      cachedRuntime = rt;
      return rt;
    }})();
  }}
  return runtimePromise;
}}

const align16 = (n: number): number => (n + 15) & ~15;

export async function mlDsa65KeygenFromSeed(
  seed: Uint8Array,
): Promise<{{ publicKey: Uint8Array<ArrayBuffer>; secretKey: Uint8Array<ArrayBuffer> }}> {{
  if (seed.byteLength !== ML_DSA_65_SEED_BYTES) {{
    throw new Error('ML-DSA-65 seed must be exactly 32 bytes');
  }}
  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const seedOff = rt.baseOffset;
  const pkOff = seedOff + align16(ML_DSA_65_SEED_BYTES);
  const skOff = pkOff + align16(ML_DSA_65_PK_BYTES);
  const total = (skOff + align16(ML_DSA_65_SK_BYTES)) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  mem.set(seed, seedOff);
  try {{
    const ok = rt.exports.mldsa65_keygen_from_seed(seedOff, pkOff, skOff);
    if (ok !== 1) throw new Error('ML-DSA-65 keygen failed');
    const view = syncMem(rt);
    const publicKey = new Uint8Array(new ArrayBuffer(ML_DSA_65_PK_BYTES));
    publicKey.set(view.subarray(pkOff, pkOff + ML_DSA_65_PK_BYTES));
    const secretKey = new Uint8Array(new ArrayBuffer(ML_DSA_65_SK_BYTES));
    secretKey.set(view.subarray(skOff, skOff + ML_DSA_65_SK_BYTES));
    return {{ publicKey, secretKey }};
  }} finally {{
    const view = syncMem(rt);
    view.fill(0, seedOff, seedOff + ML_DSA_65_SEED_BYTES);
    view.fill(0, skOff, skOff + ML_DSA_65_SK_BYTES);
  }}
}}

export async function mlDsa65GenerateKeypair(): Promise<{{
  seed: Uint8Array<ArrayBuffer>;
  publicKey: Uint8Array<ArrayBuffer>;
}}> {{
  const seed = new Uint8Array(new ArrayBuffer(ML_DSA_65_SEED_BYTES));
  crypto.getRandomValues(seed);
  const {{ publicKey, secretKey }} = await mlDsa65KeygenFromSeed(seed);
  secretKey.fill(0);
  return {{ seed, publicKey }};
}}

export async function wipeMlDsa65SignCache(): Promise<void> {{
  if (cachedRuntime) {{
    cachedRuntime.exports.mldsa65_wipe_sign_cache();
    return;
  }}
  if (!runtimePromise) return;
  const rt = await runtimePromise;
  rt.exports.mldsa65_wipe_sign_cache();
}}

export async function mlDsa65SignFromSeed(
  seed: Uint8Array,
  message: Uint8Array,
  context: Uint8Array = new Uint8Array(0),
  rnd?: Uint8Array,
): Promise<Uint8Array<ArrayBuffer>> {{
  if (seed.byteLength !== ML_DSA_65_SEED_BYTES) {{
    throw new Error('ML-DSA-65 seed must be exactly 32 bytes');
  }}
  if (context.byteLength > 255) {{
    throw new Error('ML-DSA-65 context exceeds 255 bytes');
  }}
  const hedge = rnd ?? crypto.getRandomValues(new Uint8Array(32));
  if (hedge.byteLength !== 32) throw new Error('ML-DSA-65 randomness must be 32 bytes');

  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const seedOff = rt.baseOffset;
  const rndOff = seedOff + align16(ML_DSA_65_SEED_BYTES);
  const ctxOff = rndOff + align16(32);
  const msgOff = ctxOff + align16(Math.max(1, context.byteLength));
  const sigOff = msgOff + align16(Math.max(1, message.byteLength));
  const total = (sigOff + align16(ML_DSA_65_SIG_BYTES)) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  mem.set(seed, seedOff);
  mem.set(hedge, rndOff);
  if (context.byteLength > 0) mem.set(context, ctxOff);
  if (message.byteLength > 0) mem.set(message, msgOff);
  try {{
    const ok = rt.exports.mldsa65_sign_from_seed(
      seedOff,
      msgOff,
      message.byteLength,
      ctxOff,
      context.byteLength,
      rndOff,
      sigOff,
    );
    if (ok !== 1) throw new Error('ML-DSA-65 signing failed');
    const view = syncMem(rt);
    const sig = new Uint8Array(new ArrayBuffer(ML_DSA_65_SIG_BYTES));
    sig.set(view.subarray(sigOff, sigOff + ML_DSA_65_SIG_BYTES));
    return sig;
  }} finally {{
    const view = syncMem(rt);
    view.fill(0, seedOff, seedOff + ML_DSA_65_SEED_BYTES);
    view.fill(0, rndOff, rndOff + 32);
  }}
}}

export async function mlDsa65SignFromSk(
  secretKey: Uint8Array,
  message: Uint8Array,
  context: Uint8Array = new Uint8Array(0),
  rnd?: Uint8Array,
  externalDomainSep = true,
): Promise<Uint8Array<ArrayBuffer>> {{
  if (secretKey.byteLength !== ML_DSA_65_SK_BYTES) {{
    throw new Error('ML-DSA-65 secret key must be 4032 bytes');
  }}
  if (context.byteLength > 255) throw new Error('ML-DSA-65 context exceeds 255 bytes');
  const hedge = rnd ?? crypto.getRandomValues(new Uint8Array(32));
  if (hedge.byteLength !== 32) throw new Error('ML-DSA-65 randomness must be 32 bytes');

  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const skOff = rt.baseOffset;
  const rndOff = skOff + align16(ML_DSA_65_SK_BYTES);
  const ctxOff = rndOff + align16(32);
  const msgOff = ctxOff + align16(Math.max(1, context.byteLength));
  const sigOff = msgOff + align16(Math.max(1, message.byteLength));
  const total = (sigOff + align16(ML_DSA_65_SIG_BYTES)) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  mem.set(secretKey, skOff);
  mem.set(hedge, rndOff);
  if (context.byteLength > 0) mem.set(context, ctxOff);
  if (message.byteLength > 0) mem.set(message, msgOff);
  try {{
    const ok = rt.exports.mldsa65_sign_from_sk(
      skOff,
      msgOff,
      message.byteLength,
      ctxOff,
      context.byteLength,
      rndOff,
      sigOff,
      externalDomainSep ? 1 : 0,
    );
    if (ok !== 1) throw new Error('ML-DSA-65 signing failed');
    const view = syncMem(rt);
    const sig = new Uint8Array(new ArrayBuffer(ML_DSA_65_SIG_BYTES));
    sig.set(view.subarray(sigOff, sigOff + ML_DSA_65_SIG_BYTES));
    return sig;
  }} finally {{
    const view = syncMem(rt);
    view.fill(0, skOff, skOff + ML_DSA_65_SK_BYTES);
    view.fill(0, rndOff, rndOff + 32);
  }}
}}

export async function mlDsa65Verify(
  publicKey: Uint8Array,
  message: Uint8Array,
  signature: Uint8Array,
  context: Uint8Array = new Uint8Array(0),
  externalDomainSep = true,
): Promise<boolean> {{
  if (
    publicKey.byteLength !== ML_DSA_65_PK_BYTES ||
    signature.byteLength !== ML_DSA_65_SIG_BYTES ||
    context.byteLength > 255
  ) {{
    return false;
  }}
  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const pkOff = rt.baseOffset;
  const sigOff = pkOff + align16(ML_DSA_65_PK_BYTES);
  const ctxOff = sigOff + align16(ML_DSA_65_SIG_BYTES);
  const msgOff = ctxOff + align16(Math.max(1, context.byteLength));
  const total = (msgOff + align16(Math.max(1, message.byteLength))) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  mem.set(publicKey, pkOff);
  mem.set(signature, sigOff);
  if (context.byteLength > 0) mem.set(context, ctxOff);
  if (message.byteLength > 0) mem.set(message, msgOff);
  return rt.exports.mldsa65_verify(
    pkOff,
    msgOff,
    message.byteLength,
    ctxOff,
    context.byteLength,
    sigOff,
    externalDomainSep ? 1 : 0,
  ) === 1;
}}

export async function sha384OnceWasm(bytes: Uint8Array): Promise<Uint8Array<ArrayBuffer>> {{
  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const inOff = rt.baseOffset;
  const outOff = inOff + align16(Math.max(1, bytes.byteLength));
  const total = (outOff + align16(SHA_384_BYTES)) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  if (bytes.byteLength > 0) mem.set(bytes, inOff);
  rt.exports.sha384_once(inOff, bytes.byteLength, outOff);
  const view = syncMem(rt);
  const out = new Uint8Array(new ArrayBuffer(SHA_384_BYTES));
  out.set(view.subarray(outOff, outOff + SHA_384_BYTES));
  return out;
}}

export async function solvePowSha384BatchWasm(
  prefix: Uint8Array,
  suffix: Uint8Array,
  startNonce: number,
  count: number,
  difficulty: number,
): Promise<number | null> {{
  if (
    prefix.byteLength + suffix.byteLength > 220 ||
    !Number.isInteger(difficulty) || difficulty < 1 || difficulty > 64 ||
    !Number.isInteger(count) || count <= 0 ||
    !Number.isInteger(startNonce) || startNonce < 0 ||
    startNonce > 0x7fff_ffff || count > 0x7fff_ffff - startNonce
  ) {{
    return null;
  }}
  const rt = cachedRuntime ?? await getPqWasmRuntime();
  const preOff = rt.baseOffset;
  const sufOff = preOff + align16(Math.max(1, prefix.byteLength));
  const total = (sufOff + align16(Math.max(1, suffix.byteLength))) - rt.baseOffset;
  const mem = ensureCapacity(rt, total);
  if (prefix.byteLength > 0) mem.set(prefix, preOff);
  if (suffix.byteLength > 0) mem.set(suffix, sufOff);
  return rt.exports.sha384_pow_batch(
    preOff,
    prefix.byteLength,
    sufOff,
    suffix.byteLength,
    startNonce >>> 0,
    count >>> 0,
    difficulty >>> 0,
  );
}}

// RFC 9881 ML-DSA-65 SPKI prefix (OID 2.16.840.1.101.3.4.3.18) -> extracts 1952-byte raw public key
const ML_DSA_65_SPKI_PREFIX = new Uint8Array([
  0x30, 0x82, 0x07, 0xb2,
  0x30, 0x0b, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x03, 0x12,
  0x03, 0x82, 0x07, 0xa1, 0x00,
]);

export function parseMlDsa65Spki(keyBytes: Uint8Array): Uint8Array<ArrayBuffer> | null {{
  if (keyBytes.byteLength === ML_DSA_65_PK_BYTES) {{
    const raw = new Uint8Array(new ArrayBuffer(ML_DSA_65_PK_BYTES));
    raw.set(keyBytes);
    return raw;
  }}
  if (keyBytes.byteLength !== ML_DSA_65_SPKI_PREFIX.byteLength + ML_DSA_65_PK_BYTES) {{
    return null;
  }}
  for (let i = 0; i < ML_DSA_65_SPKI_PREFIX.byteLength; i++) {{
    if (keyBytes[i] !== ML_DSA_65_SPKI_PREFIX[i]) return null;
  }}
  const raw = new Uint8Array(new ArrayBuffer(ML_DSA_65_PK_BYTES));
  raw.set(keyBytes.subarray(ML_DSA_65_SPKI_PREFIX.byteLength));
  return raw;
}}
"""


def _check_generated() -> int:
    if not SRC_FILE.exists():
        sys.stderr.write(f"Missing Wasm source file: {SRC_FILE}\n")
        return 1
    if not OUT_WASM_FILE.exists():
        sys.stderr.write(f"Missing generated PQC Wasm binary: {OUT_WASM_FILE}\n")
        return 1
    if not OUT_FILE.exists():
        sys.stderr.write(f"Missing generated PQC Wasm module: {OUT_FILE}\n")
        return 1
    src_sha = _sha384_hex(SRC_FILE.read_bytes())
    wasm_bytes = OUT_WASM_FILE.read_bytes()
    text = OUT_FILE.read_text(encoding="utf-8")
    m_src = re.search(r"export const PQ_WASM_SOURCE_SHA384 = '([0-9a-f]{96})';", text)
    m_bin = re.search(r"export const PQ_WASM_BINARY_SHA384 = '([0-9a-f]{96})';", text)
    m_len = re.search(r"export const PQ_WASM_BYTE_LENGTH = (\d+);", text)
    if not (m_src and m_bin and m_len):
        sys.stderr.write(f"Malformed generated PQC Wasm module: {OUT_FILE}\n")
        return 1
    if m_src.group(1) != src_sha:
        sys.stderr.write(
            f"PQC Wasm source drift: wasm/pq_wasm.cpp SHA-384 ({src_sha[:16]}...) "
            f"differs from {OUT_FILE.name} ({m_src.group(1)[:16]}...). "
            "Run: python3 tools/build_wasm.py\n"
        )
        return 1
    if len(wasm_bytes) != int(m_len.group(1)):
        sys.stderr.write("PQC Wasm byte length mismatch.\n")
        return 1
    if not wasm_bytes.startswith(b"\x00asm\x01\x00\x00\x00"):
        sys.stderr.write("PQC Wasm binary lacks valid WebAssembly header.\n")
        return 1
    bin_sha = _sha384_hex(wasm_bytes)
    if bin_sha != m_bin.group(1):
        sys.stderr.write("PQC Wasm binary SHA-384 integrity mismatch.\n")
        return 1
    expected_ts = _render_ts(src_sha, wasm_bytes)
    if text != expected_ts:
        sys.stderr.write(f"PQC Wasm wrapper drift: regenerate {OUT_FILE.name} with python3 tools/build_wasm.py\n")
        return 1
    if not OUT_URL_MJS.exists() or OUT_URL_MJS.read_text(encoding="utf-8") != PQ_URL_MJS_CONTENT:
        sys.stderr.write(f"PQC Wasm URL shim drift: regenerate {OUT_URL_MJS.name} with python3 tools/build_wasm.py\n")
        return 1
    if not OUT_URL_DMTS.exists() or OUT_URL_DMTS.read_text(encoding="utf-8") != PQ_URL_DMTS_CONTENT:
        sys.stderr.write(f"PQC Wasm URL declaration drift: regenerate {OUT_URL_DMTS.name} with python3 tools/build_wasm.py\n")
        return 1
    print(
        f"PQC Wasm check passed: {OUT_WASM_FILE.relative_to(REPO_ROOT)} + {OUT_FILE.name} "
        f"({len(wasm_bytes)} B, source SHA-384 {src_sha[:16]}...)."
    )
    return 0


def _render_backdrop_ts(source_sha384: str, wasm_bytes: bytes) -> str:
    binary_sha384 = _sha384_hex(wasm_bytes)
    return f"""// GENERATED FILE — DO NOT HAND-EDIT.
// Source: wasm/backdrop_wasm.cpp + wasm/backdrop_kernel.hpp
// Binary: web/src/authoring/backdrop/backdrop-kernel.wasm
// Producer: python3 tools/build_wasm.py

export const BACKDROP_WASM_SOURCE_SHA384 = '{source_sha384}';
export const BACKDROP_WASM_BINARY_SHA384 = '{binary_sha384}';
export const BACKDROP_WASM_BYTE_LENGTH = {len(wasm_bytes)};

export interface BackdropWasmExports {{
  readonly memory: WebAssembly.Memory;
  readonly bk_in_ptr: () => number;
  readonly bk_in_cap: () => number;
  readonly bk_out_ptr: () => number;
  readonly bk_out_cap: () => number;
  readonly bk_meta_ptr: () => number;
  readonly bk_sculpt_commit_base: (inLen: number) => number;
  readonly bk_sculpt_preview_draft: (draftLen: number) => number;
  readonly bk_sculpt_bake_fbp1: (inLen: number) => number;
  readonly bk_formula_bake_fbp1: (inLen: number) => number;
}}

async function loadBackdropWasmModule(): Promise<WebAssembly.Module> {{
  if (typeof __dirname === 'string') {{
    const fsSpec = 'node:fs/promises';
    const pathSpec = 'node:path';
    const fsMod = (await import(/* @vite-ignore */ fsSpec)) as {{
      readFile: (path: string | URL) => Promise<Uint8Array<ArrayBuffer>>;
    }};
    const pathMod = (await import(/* @vite-ignore */ pathSpec)) as {{
      join: (...parts: string[]) => string;
    }};
    return WebAssembly.compile(await fsMod.readFile(pathMod.join(__dirname, 'backdrop-kernel.wasm')));
  }}
  const {{ BACKDROP_WASM_URL: url }} = await import('./backdrop-kernel.wasm-url.mjs');
  if (url.protocol === 'file:') {{
    const fsSpec = 'node:fs/promises';
    const fsMod = (await import(/* @vite-ignore */ fsSpec)) as {{
      readFile: (path: URL) => Promise<Uint8Array<ArrayBuffer>>;
    }};
    return WebAssembly.compile(await fsMod.readFile(url));
  }}
  if (typeof WebAssembly.compileStreaming === 'function') {{
    try {{
      return await WebAssembly.compileStreaming(fetch(url));
    }} catch {{
      // Fallback when server omits application/wasm or under custom fetch mocks.
    }}
  }}
  const res = await fetch(url);
  if (!res.ok) throw new Error(`Failed to fetch Backdrop Wasm binary (${{res.status}})`);
  return WebAssembly.compile(await res.arrayBuffer());
}}

let backdropModulePromise: Promise<WebAssembly.Module> | null = null;

export function getBackdropWasmModule(): Promise<WebAssembly.Module> {{
  if (!backdropModulePromise) {{
    backdropModulePromise = loadBackdropWasmModule();
  }}
  return backdropModulePromise;
}}

export async function instantiateBackdropWasm(): Promise<BackdropWasmExports> {{
  const mod = await getBackdropWasmModule();
  const instance = await WebAssembly.instantiate(mod, {{}});
  return instance.exports as unknown as BackdropWasmExports;
}}
"""


def _check_backdrop_generated() -> int:
    for p in BACKDROP_SRC_FILES:
        if not p.exists():
            sys.stderr.write(f"Missing backdrop Wasm source file: {p}\n")
            return 1
    if not BACKDROP_OUT_WASM_FILE.exists():
        sys.stderr.write(f"Missing generated backdrop Wasm binary: {BACKDROP_OUT_WASM_FILE}\n")
        return 1
    if not BACKDROP_OUT_FILE.exists():
        sys.stderr.write(f"Missing generated backdrop Wasm module: {BACKDROP_OUT_FILE}\n")
        return 1
    src_sha = _sha384_files(BACKDROP_SRC_FILES)
    wasm_bytes = BACKDROP_OUT_WASM_FILE.read_bytes()
    text = BACKDROP_OUT_FILE.read_text(encoding="utf-8")
    m_src = re.search(r"export const BACKDROP_WASM_SOURCE_SHA384 = '([0-9a-f]{96})';", text)
    m_bin = re.search(r"export const BACKDROP_WASM_BINARY_SHA384 = '([0-9a-f]{96})';", text)
    m_len = re.search(r"export const BACKDROP_WASM_BYTE_LENGTH = (\d+);", text)
    if not (m_src and m_bin and m_len):
        sys.stderr.write(f"Malformed generated backdrop Wasm module: {BACKDROP_OUT_FILE}\n")
        return 1
    if m_src.group(1) != src_sha:
        sys.stderr.write(
            f"Backdrop Wasm source drift: wasm/backdrop_* SHA-384 ({src_sha[:16]}...) "
            f"differs from {BACKDROP_OUT_FILE.name} ({m_src.group(1)[:16]}...). "
            "Run: python3 tools/build_wasm.py --only backdrop\n"
        )
        return 1
    if len(wasm_bytes) != int(m_len.group(1)):
        sys.stderr.write("Backdrop Wasm byte length mismatch.\n")
        return 1
    if not wasm_bytes.startswith(b"\x00asm\x01\x00\x00\x00"):
        sys.stderr.write("Backdrop Wasm binary lacks valid WebAssembly header.\n")
        return 1
    bin_sha = _sha384_hex(wasm_bytes)
    if bin_sha != m_bin.group(1):
        sys.stderr.write("Backdrop Wasm binary SHA-384 integrity mismatch.\n")
        return 1
    expected_ts = _render_backdrop_ts(src_sha, wasm_bytes)
    if text != expected_ts:
        sys.stderr.write(f"Backdrop Wasm wrapper drift: regenerate {BACKDROP_OUT_FILE.name} with python3 tools/build_wasm.py --only backdrop\n")
        return 1
    if not BACKDROP_OUT_URL_MJS.exists() or BACKDROP_OUT_URL_MJS.read_text(encoding="utf-8") != BACKDROP_URL_MJS_CONTENT:
        sys.stderr.write(f"Backdrop Wasm URL shim drift: regenerate {BACKDROP_OUT_URL_MJS.name} with python3 tools/build_wasm.py --only backdrop\n")
        return 1
    if not BACKDROP_OUT_URL_DMTS.exists() or BACKDROP_OUT_URL_DMTS.read_text(encoding="utf-8") != BACKDROP_URL_DMTS_CONTENT:
        sys.stderr.write(f"Backdrop Wasm URL declaration drift: regenerate {BACKDROP_OUT_URL_DMTS.name} with python3 tools/build_wasm.py --only backdrop\n")
        return 1
    print(
        f"Backdrop Wasm check passed: {BACKDROP_OUT_WASM_FILE.relative_to(REPO_ROOT)} + {BACKDROP_OUT_FILE.name} "
        f"({len(wasm_bytes)} B, source SHA-384 {src_sha[:16]}...)."
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Build/check freestanding wasm32 PQC & backdrop kernel modules.")
    parser.add_argument("--check", action="store_true", help="Verify source and binary SHA-384 parity without rebuilding.")
    parser.add_argument(
        "--only",
        choices=("all", "pq", "backdrop"),
        default="all",
        help="Select which freestanding wasm32 module(s) to build or check.",
    )
    args = parser.parse_args()

    if args.check:
        rc = 0
        if args.only in ("all", "pq"):
            rc |= _check_generated()
        if args.only in ("all", "backdrop"):
            rc |= _check_backdrop_generated()
        return rc

    if args.only in ("all", "pq"):
        src_sha = _sha384_hex(SRC_FILE.read_bytes())
        wasm_bytes = _compile_wasm()
        OUT_WASM_FILE.write_bytes(wasm_bytes)
        OUT_URL_MJS.write_text(PQ_URL_MJS_CONTENT, encoding="utf-8")
        OUT_URL_DMTS.write_text(PQ_URL_DMTS_CONTENT, encoding="utf-8")
        ts_code = _render_ts(src_sha, wasm_bytes)
        OUT_FILE.write_text(ts_code, encoding="utf-8")
        print(
            f"Built {OUT_WASM_FILE.relative_to(REPO_ROOT)} + {OUT_FILE.name}: {len(wasm_bytes)} bytes "
            f"(source SHA-384 {src_sha[:16]}..., binary SHA-384 {_sha384_hex(wasm_bytes)[:16]}...)."
        )

    if args.only in ("all", "backdrop"):
        src_sha = _sha384_files(BACKDROP_SRC_FILES)
        wasm_bytes = _compile_backdrop_wasm()
        BACKDROP_OUT_WASM_FILE.write_bytes(wasm_bytes)
        BACKDROP_OUT_URL_MJS.write_text(BACKDROP_URL_MJS_CONTENT, encoding="utf-8")
        BACKDROP_OUT_URL_DMTS.write_text(BACKDROP_URL_DMTS_CONTENT, encoding="utf-8")
        ts_code = _render_backdrop_ts(src_sha, wasm_bytes)
        BACKDROP_OUT_FILE.write_text(ts_code, encoding="utf-8")
        print(
            f"Built {BACKDROP_OUT_WASM_FILE.relative_to(REPO_ROOT)} + {BACKDROP_OUT_FILE.name}: {len(wasm_bytes)} bytes "
            f"(source SHA-384 {src_sha[:16]}..., binary SHA-384 {_sha384_hex(wasm_bytes)[:16]}...)."
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
