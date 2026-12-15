// GENERATED FILE — DO NOT HAND-EDIT.
// Source: wasm/backdrop_wasm.cpp + wasm/backdrop_kernel.hpp
// Binary: web/src/authoring/backdrop/backdrop-kernel.wasm
// Producer: python3 tools/build_wasm.py

export const BACKDROP_WASM_SOURCE_SHA384 = '639d93a93ea32d763dae83f3ba6442dd7737644de81a9ca4b9769dbce39195327e1f73169fe9fdd6f22d0afd39d5ccc1';
export const BACKDROP_WASM_BINARY_SHA384 = '691da1b027099667e3bf940298348b88d2a43f851ea959c35019e763c518f150ac79522905db831e36be68f19e75eaa9';
export const BACKDROP_WASM_BYTE_LENGTH = 86539;

export interface BackdropWasmExports {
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
}

async function loadBackdropWasmModule(): Promise<WebAssembly.Module> {
  if (typeof __dirname === 'string') {
    const fsSpec = 'node:fs/promises';
    const pathSpec = 'node:path';
    const fsMod = (await import(/* @vite-ignore */ fsSpec)) as {
      readFile: (path: string | URL) => Promise<Uint8Array<ArrayBuffer>>;
    };
    const pathMod = (await import(/* @vite-ignore */ pathSpec)) as {
      join: (...parts: string[]) => string;
    };
    return WebAssembly.compile(await fsMod.readFile(pathMod.join(__dirname, 'backdrop-kernel.wasm')));
  }
  const { BACKDROP_WASM_URL: url } = await import('./backdrop-kernel.wasm-url.mjs');
  if (url.protocol === 'file:') {
    const fsSpec = 'node:fs/promises';
    const fsMod = (await import(/* @vite-ignore */ fsSpec)) as {
      readFile: (path: URL) => Promise<Uint8Array<ArrayBuffer>>;
    };
    return WebAssembly.compile(await fsMod.readFile(url));
  }
  if (typeof WebAssembly.compileStreaming === 'function') {
    try {
      return await WebAssembly.compileStreaming(fetch(url));
    } catch {
      // Fallback when server omits application/wasm or under custom fetch mocks.
    }
  }
  const res = await fetch(url);
  if (!res.ok) throw new Error(`Failed to fetch Backdrop Wasm binary (${res.status})`);
  return WebAssembly.compile(await res.arrayBuffer());
}

let backdropModulePromise: Promise<WebAssembly.Module> | null = null;

export function getBackdropWasmModule(): Promise<WebAssembly.Module> {
  if (!backdropModulePromise) {
    backdropModulePromise = loadBackdropWasmModule();
  }
  return backdropModulePromise;
}

export async function instantiateBackdropWasm(): Promise<BackdropWasmExports> {
  const mod = await getBackdropWasmModule();
  const instance = await WebAssembly.instantiate(mod, {});
  return instance.exports as unknown as BackdropWasmExports;
}
