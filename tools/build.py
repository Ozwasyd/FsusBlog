#!/usr/bin/env python3
"""Pure C++23 Named-Module DAG build system for FsusBlogV3 (Clang + import std)."""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys


def compiler_signature(clang: str, flags: list[str], std_cppm: str, libcxx_dir: str) -> str:
    """Key PCMs and native objects on Clang's effective target, including virtualized CPU features."""
    # -### prints the resolved cc1 invocation (compiler version, triple, CPU, enabled and
    # disabled features) without compiling. A fixed input and no output keep the key stable.
    probe = subprocess.run(
        [clang, *flags, '-###', '-fsyntax-only', '-x', 'c++', '/dev/null'],
        capture_output=True, check=True,
    )
    digest = hashlib.sha256(probe.stderr).hexdigest()
    return '\n'.join((' '.join(flags), clang, std_cppm, libcxx_dir, digest))


def find_clang_and_std():
    env_clang = os.environ.get('CLANGXX')
    env_std = os.environ.get('STD_CPPM')
    if env_clang and env_std:
        return env_clang, env_std, os.environ.get('LIBCXX_DIR', '')
    candidates = [
        ('/opt/homebrew/opt/llvm/bin/clang++', '/opt/homebrew/opt/llvm/share/libc++/v1/std.cppm', '/opt/homebrew/opt/llvm/lib/c++'),
        ('/usr/local/opt/llvm/bin/clang++', '/usr/local/opt/llvm/share/libc++/v1/std.cppm', '/usr/local/opt/llvm/lib/c++'),
        ('/usr/bin/clang++-20', '/usr/lib/llvm-20/share/libc++/v1/std.cppm', '/usr/lib/llvm-20/lib'),
        ('/usr/bin/clang++-19', '/usr/lib/llvm-19/share/libc++/v1/std.cppm', '/usr/lib/llvm-19/lib'),
    ]
    for c, s, l in candidates:
        if os.path.exists(c) and os.path.exists(s):
            return c, s, l if os.path.isdir(l) else ''
    clang = shutil.which('clang++-20') or shutil.which('clang++-19') or shutil.which('clang++')
    if not clang:
        raise RuntimeError('clang++ not found')
    for std_p in ['/usr/lib/llvm-20/share/libc++/v1/std.cppm', '/usr/lib/llvm-19/share/libc++/v1/std.cppm', '/usr/share/libc++/v1/std.cppm']:
        if os.path.exists(std_p):
            return clang, std_p, ''
    raise RuntimeError('Could not locate libc++ std.cppm; set CLANGXX and STD_CPPM')


EXPORT_RE = re.compile(r'^\s*export\s+module\s+([A-Za-z0-9_.]+)\s*;', re.MULTILINE)
IMPL_MOD_RE = re.compile(r'^\s*module\s+([A-Za-z0-9_.]+)\s*;', re.MULTILINE)
IMPORT_RE = re.compile(r'^\s*(?:export\s+)?import\s+([A-Za-z0-9_.]+)\s*;', re.MULTILINE)

VALID_TARGETS = {
    'prod',
    'native-tests',
    'pg-tests',
    'bench',
    'all',
}


def run_cmd(cmd: list[str], desc: str):
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write(f'FAILED: {desc}\nCMD: {" ".join(cmd)}\n{res.stderr}\n')
        sys.exit(res.returncode)
    if res.stderr.strip():
        sys.stderr.write(res.stderr)


def topo_sort_modules(modules: dict[str, dict], external_modules: set[str] | None = None) -> list[str]:
    known_external = external_modules or set()
    ordered: list[str] = []
    state: dict[str, int] = {}

    def visit(name: str):
        if name in known_external:
            return
        st = state.get(name, 0)
        if st == 2:
            return
        if st == 1:
            raise RuntimeError(f'Cyclic module dependency involving {name}')
        if name not in modules:
            raise RuntimeError(f'Unknown imported module: {name}')
        state[name] = 1
        for dep in modules[name]['imports']:
            visit(dep)
        state[name] = 2
        ordered.append(name)

    for mname in modules:
        visit(mname)
    return ordered


def discover_modules(paths: list[pathlib.Path]) -> dict[str, dict]:
    modules: dict[str, dict] = {}
    for f in sorted(paths):
        txt = f.read_text(encoding='utf-8')
        m = EXPORT_RE.search(txt)
        if not m:
            raise RuntimeError(f'{f} missing export module declaration')
        mod_name = m.group(1)
        imports = [imp for imp in IMPORT_RE.findall(txt) if imp != 'std']
        modules[mod_name] = {'path': f, 'imports': imports}
    return modules


def needs_link(out_bin: pathlib.Path, inputs: list[pathlib.Path]) -> bool:
    if not out_bin.exists():
        return True
    bin_mtime = out_bin.stat().st_mtime
    return any(p.stat().st_mtime > bin_mtime for p in inputs)


def parse_targets(raw_targets: list[str], args: argparse.Namespace) -> set[str]:
    selected: set[str] = set()
    if raw_targets:
        for item in raw_targets:
            for tok in item.split(','):
                tok = tok.strip()
                if not tok:
                    continue
                if tok not in VALID_TARGETS:
                    raise SystemExit(f'Unknown target: {tok!r} (valid: {", ".join(sorted(VALID_TARGETS))})')
                if tok == 'all':
                    selected.update({'prod', 'native-tests', 'pg-tests', 'bench'})
                else:
                    selected.add(tok)
    else:
        selected.add('prod')

    if args.selftest or args.run_selftest:
        selected.add('native-tests')
    if args.pg_bench:
        selected.update({'pg-tests', 'bench'})
    return selected


def write_compdb(
    repo: pathlib.Path,
    clang: str,
    std_cppm: str,
    cxxflags: list[str],
    warnflags: list[str],
    pcm_dir: pathlib.Path,
    test_pcm_dir: pathlib.Path,
    obj_dir: pathlib.Path,
    test_obj_dir: pathlib.Path,
) -> pathlib.Path:
    """Emit compile_commands.json at the repo root for CLion/clangd across src/, tests/, and wasm/."""
    entries: list[dict[str, object]] = []
    repo_str = str(repo)
    prod_mod_flags = [f'-fprebuilt-module-path={pcm_dir}']
    test_mod_flags = [f'-fprebuilt-module-path={pcm_dir}', f'-fprebuilt-module-path={test_pcm_dir}']

    def add_entry(src: pathlib.Path, out_obj: pathlib.Path, extra_flags: list[str], compiler: str = clang, base_flags: list[str] | None = None):
        flags = cxxflags if base_flags is None else base_flags
        entries.append({
            'directory': repo_str,
            'file': str(src),
            'output': str(out_obj),
            'arguments': [compiler, *flags, *extra_flags, '-c', str(src), '-o', str(out_obj)],
        })

    # Standard library module interface
    entries.append({
        'directory': repo_str,
        'file': std_cppm,
        'output': str(pcm_dir / 'std.pcm'),
        'arguments': [clang, *cxxflags, '-Wno-reserved-module-identifier', '--precompile', std_cppm, '-o', str(pcm_dir / 'std.pcm')],
    })

    # 1. Production C++23 named module interfaces and implementation units under src/
    for f in sorted((repo / 'src').rglob('*.cppm')):
        rel = f.relative_to(repo / 'src')
        add_entry(f, obj_dir / ('__'.join(rel.parts) + '.o'), [*warnflags, *prod_mod_flags])
    for f in sorted((repo / 'src').rglob('*.cpp')):
        if 'wasm' in f.parts:
            continue
        rel = f.relative_to(repo / 'src')
        add_entry(f, obj_dir / ('__'.join(rel.parts) + '.o'), [*warnflags, *prod_mod_flags])

    # 2. Test-only C++23 modules, native/PG tests, and benchmarks
    tests_native = repo / 'tests' / 'native'
    if tests_native.exists():
        for f in sorted(tests_native.rglob('*.cppm')):
            rel = f.relative_to(repo)
            add_entry(f, test_obj_dir / ('__'.join(rel.parts) + '.o'), [*warnflags, *test_mod_flags])
        for f in sorted(tests_native.rglob('*.cpp')):
            rel = f.relative_to(repo)
            add_entry(f, test_obj_dir / ('__'.join(rel.parts) + '.o'), [*warnflags, *test_mod_flags])
    tests_bench = repo / 'tests' / 'bench'
    if tests_bench.exists():
        for f in sorted(tests_bench.glob('*.cpp')):
            rel = f.relative_to(repo)
            add_entry(f, test_obj_dir / ('__'.join(rel.parts) + '.o'), [*warnflags, *test_mod_flags])

    # 3. Freestanding wasm32 kernels (reusing canonical flags from tools/build_wasm.py)
    tools_dir = str(repo / 'tools')
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    import build_wasm  # type: ignore[import-not-found]

    wasm_clang = build_wasm.find_wasm_clang() or clang
    wasm_flags = list(build_wasm.WASM_COMPILE_FLAGS)
    for wf in build_wasm.wasm_source_files():
        if wf.exists():
            add_entry(wf, obj_dir / f'wasm__{wf.stem}.o', [], compiler=wasm_clang, base_flags=wasm_flags)

    out_path = repo / 'compile_commands.json'
    out_path.write_text(json.dumps(entries, indent=2) + '\n', encoding='utf-8')
    return out_path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--pcm-only', action='store_true', help='Only generate sources and precompile .cppm -> .pcm')
    ap.add_argument('--clean', action='store_true', help='Clean build directory before building')
    ap.add_argument('--debug', action='store_true', help='Build with debug symbols (-O0 -g -fno-omit-frame-pointer) and disable ThinLTO')
    ap.add_argument('--compdb', action='store_true', help='Write compile_commands.json at repo root covering src/, tests/, and wasm/')
    ap.add_argument('--no-lto', action='store_true', help='Disable ThinLTO for faster debug/incremental link')
    ap.add_argument('--native', action='store_true', default=True, help='Enable -march=native/-mcpu=native tuning (default)')
    ap.add_argument('--portable', action='store_true', help='Disable native tuning and build portable baseline ISA')
    ap.add_argument('--pgo-gen', action='store_true', help='Build with PGO profile generation (-fprofile-instr-generate)')
    ap.add_argument('--pgo-use', type=str, default='', help='Build with PGO profile data (-fprofile-instr-use=...)')
    ap.add_argument('--selftest', action='store_true', help='Also build modular tests/native/ -> build/bin/fsusblog-test-native')
    ap.add_argument('--run-selftest', action='store_true', help='Build and immediately execute build/bin/fsusblog-test-native')
    ap.add_argument('--pg-bench', action='store_true', help='Also build PG integration tests and benchmark binaries')
    ap.add_argument(
        '--targets',
        action='append',
        default=[],
        help='Comma-separated build targets: prod,native-tests,pg-tests,bench,all',
    )
    ap.add_argument('-j', '--jobs', type=int, default=max(1, min(8, os.cpu_count() or 4)), help='Parallel compilation jobs')
    args = ap.parse_args()

    if args.debug and (args.pgo_gen or args.pgo_use):
        raise SystemExit('--debug cannot be combined with --pgo-gen or --pgo-use')

    explicit_build = bool(args.targets or args.selftest or args.run_selftest or args.pg_bench or args.pcm_only or args.clean)
    compdb_only = args.compdb and not explicit_build
    selected_targets = parse_targets(args.targets, args)

    repo = pathlib.Path(__file__).resolve().parent.parent
    build_dir = repo / 'build'
    pcm_dir = build_dir / 'pcm'
    obj_dir = build_dir / 'obj'
    test_pcm_dir = build_dir / 'pcm_test'
    test_obj_dir = build_dir / 'obj_test'
    bin_dir = build_dir / 'bin'

    if not compdb_only:
        if args.clean and build_dir.exists():
            shutil.rmtree(build_dir)
        for d in (pcm_dir, obj_dir, test_pcm_dir, test_obj_dir, bin_dir):
            d.mkdir(parents=True, exist_ok=True)

        if not (repo / 'src' / 'wire' / 'wire_generated.cppm').exists():
            run_cmd([sys.executable, str(repo / 'tools' / 'generate_wire.py')], 'generate_wire')
        if not (repo / 'src' / 'base' / 'resources.cppm').exists():
            run_cmd([sys.executable, str(repo / 'tools' / 'embed_resources.py')], 'embed_resources')

    clang, std_cppm, libcxx_dir = find_clang_and_std()
    opt_flags = ['-O0', '-g', '-fno-omit-frame-pointer'] if args.debug else ['-O3', '-fomit-frame-pointer']
    cxxflags = ['-std=c++23', *opt_flags]
    pcm_obj_flags = ['-std=c++23', *opt_flags]
    link_opt_flags = []
    if sys.platform.startswith('linux'):
        cxxflags.extend(['-stdlib=libc++', '-pthread', '-fPIC'])
        pcm_obj_flags.extend(['-pthread', '-fPIC'])
        link_opt_flags.extend(['-stdlib=libc++', '-pthread'])
        # LLVM 19 libc++ gates std::jthread behind -fexperimental-library; LLVM 20+ enables it by default
        ver_out = subprocess.run([clang, '--version'], capture_output=True, text=True).stdout
        vm = re.search(r'clang version (\d+)\.', ver_out)
        if vm and int(vm.group(1)) < 20:
            cxxflags.append('-fexperimental-library')
            link_opt_flags.append('-fexperimental-library')
    mach = platform.machine().lower()
    use_native = args.native and not args.portable
    if use_native:
        if mach in ('arm64', 'aarch64'):
            arch_flags = ['-mcpu=native']
            if sys.platform == 'darwin':
                probe = subprocess.run(
                    [clang, '-mcpu=native', '-dM', '-E', '-x', 'c', '/dev/null'],
                    capture_output=True, text=True,
                )
                if probe.returncode == 0 and '__ARM_FEATURE_CRYPTO' not in probe.stdout:
                    # Virtualized Apple Silicon runners can degrade -mcpu=native to generic ARMv8.0.
                    arch_flags = ['-mcpu=apple-m1']
        else:
            arch_flags = ['-march=native']
            if sys.platform.startswith('linux'):
                arch_flags.append('-fno-plt')
    elif mach in ('arm64', 'aarch64'):
        arch_flags = ['-march=armv8-a+crc+crypto']
    elif mach in ('x86_64', 'amd64'):
        arch_flags = ['-march=x86-64', '-msse4.2', '-maes', '-mpclmul']
        if sys.platform.startswith('linux'):
            arch_flags.append('-fno-plt')
    else:
        arch_flags = []
    cxxflags.extend(arch_flags)
    pcm_obj_flags.extend(arch_flags)
    asmflags = [*arch_flags]
    if args.debug:
        asmflags.append('-g')
    if sys.platform.startswith('linux'):
        asmflags.append('-fPIC')
        link_opt_flags.append('-ldl')

    # ThinLTO + optional PGO for cross-module inlining across C++23 named modules
    if not args.no_lto and not args.pcm_only and not args.debug:
        cxxflags.append('-flto=thin')
        pcm_obj_flags.append('-flto=thin')
        link_opt_flags.append('-flto=thin')
        if sys.platform.startswith('linux'):
            lld_bin = shutil.which('ld.lld-20') or shutil.which('ld.lld-19') or shutil.which('ld.lld')
            if lld_bin:
                link_opt_flags.append(f'-fuse-ld={lld_bin}')
            else:
                link_opt_flags.append('-fuse-ld=lld')
    if args.pgo_gen:
        cxxflags.append('-fprofile-instr-generate')
        pcm_obj_flags.append('-fprofile-instr-generate')
        link_opt_flags.append('-fprofile-instr-generate')
    elif args.pgo_use:
        cxxflags.append(f'-fprofile-instr-use={args.pgo_use}')
        pcm_obj_flags.append(f'-fprofile-instr-use={args.pgo_use}')
        link_opt_flags.append(f'-fprofile-instr-use={args.pgo_use}')

    warnflags = ['-Wall', '-Wextra', '-Wpedantic', '-Wno-unused-parameter']

    if compdb_only:
        out_compdb = write_compdb(repo, clang, std_cppm, cxxflags, warnflags, pcm_dir, test_pcm_dir, obj_dir, test_obj_dir)
        print(f'Wrote {out_compdb.relative_to(repo)}')
        flags_stamp = build_dir / 'flags.stamp'
        expected_sig = compiler_signature(clang, cxxflags, std_cppm, libcxx_dir)
        if not (pcm_dir / 'std.pcm').exists():
            print('Note: build/pcm/std.pcm not found; run with --targets all --compdb (or --debug --targets all --compdb) to precompile PCMs.')
        elif flags_stamp.exists() and flags_stamp.read_text(encoding='utf-8') != expected_sig:
            print('Note: existing build/pcm/ was compiled with different flags than compile_commands.json.')
        return 0

    # Detect flag changes so switching between LTO/no-LTO/debug/PGO rebuilds cleanly without stale PCM/obj ABI mismatch
    flags_stamp = build_dir / 'flags.stamp'
    flags_sig = compiler_signature(clang, cxxflags, std_cppm, libcxx_dir)
    if flags_stamp.exists() and flags_stamp.read_text(encoding='utf-8') != flags_sig:
        for d in (pcm_dir, obj_dir, test_pcm_dir, test_obj_dir, bin_dir):
            shutil.rmtree(d, ignore_errors=True)
            d.mkdir(parents=True, exist_ok=True)
    flags_stamp.write_text(flags_sig, encoding='utf-8')

    std_pcm = pcm_dir / 'std.pcm'
    std_obj = obj_dir / 'std.pcm.o'
    if not std_pcm.exists():
        print('Precompiling C++23 module std...')
        run_cmd([clang, *cxxflags, '-Wno-reserved-module-identifier', '--precompile', std_cppm, '-o', str(std_pcm)], 'std.pcm')
    if not args.pcm_only and (not std_obj.exists() or std_pcm.stat().st_mtime > std_obj.stat().st_mtime):
        run_cmd([clang, *pcm_obj_flags, '-c', str(std_pcm), '-o', str(std_obj)], 'std.pcm.o')

    # 1. Production C++23 named modules under src/
    modules = discover_modules(list((repo / 'src').rglob('*.cppm')))
    ordered = topo_sort_modules(modules)

    pcm_objs = [std_obj]
    pcm_obj_jobs = []
    for mname in ordered:
        src_file = modules[mname]['path']
        pcm_file = pcm_dir / f'{mname}.pcm'
        obj_file = obj_dir / f'{mname}.pcm.o'
        dep_mtimes = [src_file.stat().st_mtime, std_pcm.stat().st_mtime]
        for dep in modules[mname]['imports']:
            dep_mtimes.append((pcm_dir / f'{dep}.pcm').stat().st_mtime)
        newest_input = max(dep_mtimes)

        if not pcm_file.exists() or newest_input > pcm_file.stat().st_mtime:
            print(f'  [PCM] {mname} ({src_file.relative_to(repo)})')
            run_cmd(
                [clang, *cxxflags, *warnflags, f'-fprebuilt-module-path={pcm_dir}', '--precompile', str(src_file), '-o', str(pcm_file)],
                f'pcm {mname}',
            )
        if not args.pcm_only:
            if not obj_file.exists() or pcm_file.stat().st_mtime > obj_file.stat().st_mtime:
                pcm_obj_jobs.append(([clang, *pcm_obj_flags, f'-fprebuilt-module-path={pcm_dir}', '-c', str(pcm_file), '-o', str(obj_file)], f'pcm.o {mname}'))
            pcm_objs.append(obj_file)

    if args.pcm_only:
        if args.compdb:
            out_compdb = write_compdb(repo, clang, std_cppm, cxxflags, warnflags, pcm_dir, test_pcm_dir, obj_dir, test_obj_dir)
            print(f'Wrote {out_compdb.relative_to(repo)}')
        print(f'Successfully precompiled {len(ordered)} C++23 modules into {pcm_dir}')
        return 0

    # 2. Test-only C++23 named modules under tests/native/ (kept isolated in build/pcm_test/)
    want_test_modules = bool(selected_targets & {'native-tests', 'pg-tests', 'bench'})
    test_modules: dict[str, dict] = {}
    test_pcm_objs: list[pathlib.Path] = []
    test_module_flags = [f'-fprebuilt-module-path={pcm_dir}', f'-fprebuilt-module-path={test_pcm_dir}']
    if want_test_modules and (repo / 'tests' / 'native').exists():
        test_modules = discover_modules(list((repo / 'tests' / 'native').rglob('*.cppm')))
        test_ordered = topo_sort_modules(test_modules, external_modules=set(modules.keys()))
        for mname in test_ordered:
            src_file = test_modules[mname]['path']
            pcm_file = test_pcm_dir / f'{mname}.pcm'
            obj_file = test_obj_dir / f'{mname}.pcm.o'
            dep_mtimes = [src_file.stat().st_mtime, std_pcm.stat().st_mtime]
            for dep in test_modules[mname]['imports']:
                dep_pcm = (pcm_dir / f'{dep}.pcm') if dep in modules else (test_pcm_dir / f'{dep}.pcm')
                dep_mtimes.append(dep_pcm.stat().st_mtime)
            newest_input = max(dep_mtimes)
            if not pcm_file.exists() or newest_input > pcm_file.stat().st_mtime:
                print(f'  [TEST-PCM] {mname} ({src_file.relative_to(repo)})')
                run_cmd(
                    [clang, *cxxflags, *warnflags, *test_module_flags, '--precompile', str(src_file), '-o', str(pcm_file)],
                    f'test-pcm {mname}',
                )
            if not obj_file.exists() or pcm_file.stat().st_mtime > obj_file.stat().st_mtime:
                pcm_obj_jobs.append(([clang, *pcm_obj_flags, *test_module_flags, '-c', str(pcm_file), '-o', str(obj_file)], f'test-pcm.o {mname}'))
            test_pcm_objs.append(obj_file)

    # 3. Compile production implementation .cpp files and hand-written .S assembly kernels under src/
    cpp_files = sorted((repo / 'src').rglob('*.cpp'))
    lib_objs: list[pathlib.Path] = []
    entry_mains: dict[str, pathlib.Path] = {}
    compile_jobs = list(pcm_obj_jobs)

    asm_arch_dir = 'arm64' if mach in ('arm64', 'aarch64') else ('x86_64' if mach in ('x86_64', 'amd64') else '')
    if asm_arch_dir:
        asm_root = repo / 'src' / 'core' / 'asm' / asm_arch_dir
        if asm_root.exists():
            for sf in sorted(asm_root.glob('*.S')):
                rel = sf.relative_to(repo / 'src')
                obj_file = obj_dir / ('__'.join(rel.parts) + '.o')
                if not obj_file.exists() or sf.stat().st_mtime > obj_file.stat().st_mtime:
                    print(f'  [ASM] src/{rel}')
                    compile_jobs.append((
                        [clang, *asmflags, '-c', str(sf), '-o', str(obj_file)],
                        f'asm {rel}',
                    ))
                lib_objs.append(obj_file)

    for f in cpp_files:
        if 'wasm' in f.parts:
            continue
        rel = f.relative_to(repo / 'src')
        is_entry = f.name in ('server_main.cpp', 'cli_main.cpp', 'plugin_worker_main.cpp')
        if is_entry and 'prod' not in selected_targets:
            continue
        stem_id = '__'.join(rel.parts) + '.o'
        obj_file = obj_dir / stem_id
        txt = f.read_text(encoding='utf-8')
        dep_mtimes = [f.stat().st_mtime, std_pcm.stat().st_mtime]
        m_impl = IMPL_MOD_RE.search(txt)
        if m_impl and m_impl.group(1) in modules:
            dep_mtimes.append((pcm_dir / f'{m_impl.group(1)}.pcm').stat().st_mtime)
        for imp in IMPORT_RE.findall(txt):
            if imp in modules:
                dep_mtimes.append((pcm_dir / f'{imp}.pcm').stat().st_mtime)
        for inc in re.findall(r'^\s*#include\s+"([^"]+)"', txt, re.MULTILINE):
            inc_path = (f.parent / inc).resolve()
            if inc_path.is_file():
                dep_mtimes.append(inc_path.stat().st_mtime)
        if not obj_file.exists() or max(dep_mtimes) > obj_file.stat().st_mtime:
            print(f'  [CXX] src/{rel}')
            compile_jobs.append((
                [clang, *cxxflags, *warnflags, f'-fprebuilt-module-path={pcm_dir}', '-c', str(f), '-o', str(obj_file)],
                f'cxx {rel}',
            ))
        if is_entry:
            entry_mains[f.name] = obj_file
        else:
            lib_objs.append(obj_file)

    def schedule_test_cpp(src_file: pathlib.Path, out_dir: pathlib.Path, extra_mod_flags: list[str]) -> pathlib.Path:
        rel = src_file.relative_to(repo)
        obj_file = out_dir / ('__'.join(rel.parts) + '.o')
        txt = src_file.read_text(encoding='utf-8')
        dep_mtimes = [src_file.stat().st_mtime, std_pcm.stat().st_mtime]
        m_impl = IMPL_MOD_RE.search(txt)
        if m_impl:
            mod = m_impl.group(1)
            if mod in modules:
                dep_mtimes.append((pcm_dir / f'{mod}.pcm').stat().st_mtime)
            elif mod in test_modules:
                dep_mtimes.append((test_pcm_dir / f'{mod}.pcm').stat().st_mtime)
        for imp in IMPORT_RE.findall(txt):
            if imp in modules:
                dep_mtimes.append((pcm_dir / f'{imp}.pcm').stat().st_mtime)
            elif imp in test_modules:
                dep_mtimes.append((test_pcm_dir / f'{imp}.pcm').stat().st_mtime)
        if not obj_file.exists() or max(dep_mtimes) > obj_file.stat().st_mtime:
            print(f'  [CXX] {rel}')
            compile_jobs.append((
                [clang, *cxxflags, *warnflags, *extra_mod_flags, '-c', str(src_file), '-o', str(obj_file)],
                f'cxx {rel}',
            ))
        return obj_file

    # 4. Schedule new modular test targets under tests/native/ and tests/bench/
    test_main_cpp = repo / 'tests' / 'native' / 'harness' / 'test_main.cpp'
    test_main_obj: pathlib.Path | None = None

    native_test_objs: list[pathlib.Path] = []
    pkcs11_token_obj: pathlib.Path | None = None
    if 'native-tests' in selected_targets and test_main_cpp.exists():
        unit_files = sorted((repo / 'tests' / 'native' / 'unit').glob('*.cpp')) if (repo / 'tests' / 'native' / 'unit').exists() else []
        int_files = sorted((repo / 'tests' / 'native' / 'integration').glob('*.cpp')) if (repo / 'tests' / 'native' / 'integration').exists() else []
        if unit_files or int_files:
            test_main_obj = schedule_test_cpp(test_main_cpp, test_obj_dir, test_module_flags)
            for src_file in (*unit_files, *int_files):
                native_test_objs.append(schedule_test_cpp(src_file, test_obj_dir, test_module_flags))
        tok_src = repo / 'tests' / 'native' / 'pkcs11_test_token.cpp'
        if tok_src.exists():
            pkcs11_token_obj = schedule_test_cpp(tok_src, test_obj_dir, test_module_flags)

    pg_test_objs: list[pathlib.Path] = []
    if 'pg-tests' in selected_targets and test_main_cpp.exists():
        pg_files = sorted((repo / 'tests' / 'native' / 'pg').glob('*.cpp')) if (repo / 'tests' / 'native' / 'pg').exists() else []
        if pg_files:
            if test_main_obj is None:
                test_main_obj = schedule_test_cpp(test_main_cpp, test_obj_dir, test_module_flags)
            for src_file in pg_files:
                pg_test_objs.append(schedule_test_cpp(src_file, test_obj_dir, test_module_flags))

    bench_bins: list[tuple[str, pathlib.Path]] = []
    if 'bench' in selected_targets and (repo / 'tests' / 'bench').exists():
        for src_name, bin_name in (
            ('native_microbench.cpp', 'fsusblog-bench-native'),
            ('pg_explain_bench.cpp', 'fsusblog-bench-pg'),
        ):
            src_file = repo / 'tests' / 'bench' / src_name
            if src_file.exists():
                bench_bins.append((bin_name, schedule_test_cpp(src_file, test_obj_dir, test_module_flags)))

    if compile_jobs:
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            futs = [pool.submit(run_cmd, cmd, desc) for cmd, desc in compile_jobs]
            for fut in futs:
                fut.result()

    ldflags = [*link_opt_flags]
    if libcxx_dir:
        ldflags.extend([f'-L{libcxx_dir}', f'-Wl,-rpath,{libcxx_dir}'])

    link_jobs = []

    def schedule_link(bin_name: str, inputs: list[pathlib.Path]):
        out_bin = bin_dir / bin_name
        if needs_link(out_bin, inputs):
            print(f'  [LINK] {out_bin.relative_to(repo)}')
            link_jobs.append((
                [clang, *ldflags, *[str(o) for o in inputs], '-o', str(out_bin)],
                f'link {bin_name}',
            ))

    if 'prod' in selected_targets:
        for bin_name, main_cpp in (
            ('fsusblog-server', 'server_main.cpp'),
            ('fsusblog-cli', 'cli_main.cpp'),
            ('fsusblog-plugin-worker', 'plugin_worker_main.cpp'),
        ):
            if main_cpp in entry_mains:
                schedule_link(bin_name, [*pcm_objs, *lib_objs, entry_mains[main_cpp]])

    if native_test_objs and test_main_obj is not None:
        schedule_link('fsusblog-test-native', [*pcm_objs, *lib_objs, *test_pcm_objs, test_main_obj, *native_test_objs])

    if pkcs11_token_obj is not None:
        tok_ext = '.dylib' if sys.platform == 'darwin' else '.so'
        tok_bin = bin_dir / f'libfsus_pkcs11_test_token{tok_ext}'
        tok_inputs = [*pcm_objs, *lib_objs, pkcs11_token_obj]
        if needs_link(tok_bin, tok_inputs):
            print(f'  [LINK] {tok_bin.relative_to(repo)}')
            shared_flags = ['-dynamiclib'] if sys.platform == 'darwin' else ['-shared']
            link_jobs.append((
                [clang, *shared_flags, *ldflags, *[str(o) for o in tok_inputs], '-o', str(tok_bin)],
                f'link {tok_bin.name}',
            ))

    if pg_test_objs and test_main_obj is not None:
        schedule_link('fsusblog-test-pg', [*pcm_objs, *lib_objs, *test_pcm_objs, test_main_obj, *pg_test_objs])

    for bin_name, bench_obj in bench_bins:
        schedule_link(bin_name, [*pcm_objs, *lib_objs, *test_pcm_objs, bench_obj])

    if link_jobs:
        with ThreadPoolExecutor(max_workers=max(1, min(4, args.jobs))) as pool:
            futs = [pool.submit(run_cmd, cmd, desc) for cmd, desc in link_jobs]
            for fut in futs:
                fut.result()

    if args.compdb:
        out_compdb = write_compdb(repo, clang, std_cppm, cxxflags, warnflags, pcm_dir, test_pcm_dir, obj_dir, test_obj_dir)
        print(f'Wrote {out_compdb.relative_to(repo)}')

    if args.run_selftest:
        res = subprocess.run([str(bin_dir / 'fsusblog-test-native')])
        return res.returncode

    return 0


if __name__ == '__main__':
    sys.exit(main())
