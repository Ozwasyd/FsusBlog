// GENERATED FILE — DO NOT HAND-EDIT.
// Source: wasm/backdrop_wasm.cpp + wasm/backdrop_kernel.hpp
// Binary: web/src/authoring/backdrop/backdrop-kernel.wasm
// Producer: python3 tools/build_wasm.py

export const BACKDROP_WASM_SOURCE_SHA384 = 'b1a46aaebdc4dd7ac081f5e39d8eeac9d359851f781ecb34cf31130d5da36e30951fcfd41bce86324d52f1de74d77ba0';
export const BACKDROP_WASM_BINARY_SHA384 = '54297040e5d9a6427b7247f02e38764ebd979fdbc3da28ecbc3e5db1ca139b9f0a0f832c6b9b89e605d1053ee9f22fa2';
export const BACKDROP_WASM_BYTE_LENGTH = 106293;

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
