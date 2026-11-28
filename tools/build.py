#!/usr/bin/env python3
"""Pure C++23 Named-Module DAG build system for FsusBlogV3 (Clang + import std)."""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys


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


def run_cmd(cmd: list[str], desc: str):
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write(f'FAILED: {desc}\nCMD: {" ".join(cmd)}\n{res.stderr}\n')
        sys.exit(res.returncode)
    if res.stderr.strip():
        sys.stderr.write(res.stderr)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--pcm-only', action='store_true', help='Only generate sources and precompile .cppm -> .pcm')
    ap.add_argument('--clean', action='store_true', help='Clean build directory before building')
    ap.add_argument('--no-lto', action='store_true', help='Disable ThinLTO for faster debug/incremental link')
    ap.add_argument('--native', action='store_true', help='Enable -march=native/-mcpu=native tuning')
    ap.add_argument('--pgo-gen', action='store_true', help='Build with PGO profile generation (-fprofile-instr-generate)')
    ap.add_argument('--pgo-use', type=str, default='', help='Build with PGO profile data (-fprofile-instr-use=...)')
    ap.add_argument('--selftest', action='store_true', help='Also build (and optionally run) tests/selftest.cpp')
    ap.add_argument('--run-selftest', action='store_true', help='Build and immediately execute build/bin/fsusblog-selftest')
    ap.add_argument('--pg-bench', action='store_true', help='Also build tests/pg_bench.cpp -> build/bin/fsusblog-pgbench')
    ap.add_argument('-j', '--jobs', type=int, default=max(1, min(8, os.cpu_count() or 4)), help='Parallel compilation jobs')
    args = ap.parse_args()

    repo = pathlib.Path(__file__).resolve().parent.parent
    build_dir = repo / 'build'
    pcm_dir = build_dir / 'pcm'
    obj_dir = build_dir / 'obj'
    bin_dir = build_dir / 'bin'

    if args.clean and build_dir.exists():
        shutil.rmtree(build_dir)
    for d in (pcm_dir, obj_dir, bin_dir):
        d.mkdir(parents=True, exist_ok=True)

    if not (repo / 'src' / 'wire' / 'wire_generated.cppm').exists():
        run_cmd([sys.executable, str(repo / 'tools' / 'generate_wire.py')], 'generate_wire')
    if not (repo / 'src' / 'base' / 'resources.cppm').exists():
        run_cmd([sys.executable, str(repo / 'tools' / 'embed_resources.py')], 'embed_resources')

    clang, std_cppm, libcxx_dir = find_clang_and_std()
    cxxflags = ['-std=c++23', '-O3', '-fomit-frame-pointer']
    pcm_obj_flags = ['-std=c++23', '-O3', '-fomit-frame-pointer']
    link_opt_flags = []
    if sys.platform.startswith('linux'):
        cxxflags.extend(['-stdlib=libc++', '-pthread'])
        pcm_obj_flags.append('-pthread')
        link_opt_flags.extend(['-stdlib=libc++', '-pthread'])
        # LLVM 19 libc++ gates std::jthread behind -fexperimental-library; LLVM 20+ enables it by default
        ver_out = subprocess.run([clang, '--version'], capture_output=True, text=True).stdout
        vm = re.search(r'clang version (\d+)\.', ver_out)
        if vm and int(vm.group(1)) < 20:
            cxxflags.append('-fexperimental-library')
            link_opt_flags.append('-fexperimental-library')
    mach = platform.machine().lower()
    if args.native:
        arch_flags = ['-mcpu=native'] if mach in ('arm64', 'aarch64') else ['-march=native']
    elif mach in ('arm64', 'aarch64'):
        arch_flags = ['-march=armv8-a+crc+crypto']
    elif mach in ('x86_64', 'amd64'):
        arch_flags = ['-msse4.2', '-maes', '-mpclmul']
        if sys.platform.startswith('linux'):
            arch_flags.append('-fno-plt')
    else:
        arch_flags = []
    cxxflags.extend(arch_flags)
    pcm_obj_flags.extend(arch_flags)

    # ThinLTO + optional PGO for cross-module inlining across C++23 named modules
    if not args.no_lto and not args.pcm_only:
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

    # Detect flag changes so switching between O2/O3/LTO/PGO rebuilds cleanly without stale PCM/obj ABI mismatch
    flags_stamp = build_dir / 'flags.stamp'
    flags_sig = ' '.join(cxxflags)
    if flags_stamp.exists() and flags_stamp.read_text(encoding='utf-8') != flags_sig:
        shutil.rmtree(pcm_dir, ignore_errors=True)
        shutil.rmtree(obj_dir, ignore_errors=True)
        pcm_dir.mkdir(parents=True, exist_ok=True)
        obj_dir.mkdir(parents=True, exist_ok=True)
    flags_stamp.write_text(flags_sig, encoding='utf-8')

    warnflags = ['-Wall', '-Wextra', '-Wpedantic', '-Wno-unused-parameter']

    std_pcm = pcm_dir / 'std.pcm'
    std_obj = obj_dir / 'std.pcm.o'
    if not std_pcm.exists():
        print('Precompiling C++23 module std...')
        run_cmd([clang, *cxxflags, '-Wno-reserved-module-identifier', '--precompile', std_cppm, '-o', str(std_pcm)], 'std.pcm')
    if not args.pcm_only and (not std_obj.exists() or std_pcm.stat().st_mtime > std_obj.stat().st_mtime):
        run_cmd([clang, *pcm_obj_flags, '-c', str(std_pcm), '-o', str(std_obj)], 'std.pcm.o')

    cppm_files = sorted((repo / 'src').rglob('*.cppm'))
    modules = {}
    for f in cppm_files:
        txt = f.read_text(encoding='utf-8')
        m = EXPORT_RE.search(txt)
        if not m:
            raise RuntimeError(f'{f} missing export module declaration')
        mod_name = m.group(1)
        imports = [imp for imp in IMPORT_RE.findall(txt) if imp != 'std']
        modules[mod_name] = {'path': f, 'imports': imports}

    ordered = []
    state = {}

    def visit(name: str):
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
        print(f'Successfully precompiled {len(ordered)} C++23 modules into {pcm_dir}')
        return 0

    cpp_files = sorted((repo / 'src').rglob('*.cpp'))
    lib_objs = []
    entry_mains = {}
    compile_jobs = list(pcm_obj_jobs)

    for f in cpp_files:
        rel = f.relative_to(repo / 'src')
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
        if not obj_file.exists() or max(dep_mtimes) > obj_file.stat().st_mtime:
            print(f'  [CXX] src/{rel}')
            compile_jobs.append((
                [clang, *cxxflags, *warnflags, f'-fprebuilt-module-path={pcm_dir}', '-c', str(f), '-o', str(obj_file)],
                f'cxx {rel}',
            ))
        if f.name in ('server_main.cpp', 'cli_main.cpp', 'plugin_worker_main.cpp'):
            entry_mains[f.name] = obj_file
        else:
            lib_objs.append(obj_file)

    build_selftest = args.selftest or args.run_selftest
    selftest_cpp = repo / 'tests' / 'selftest.cpp'
    selftest_obj = obj_dir / 'tests__selftest.cpp.o'
    if build_selftest and selftest_cpp.exists():
        txt = selftest_cpp.read_text(encoding='utf-8')
        dep_mtimes = [selftest_cpp.stat().st_mtime, std_pcm.stat().st_mtime]
        for imp in IMPORT_RE.findall(txt):
            if imp in modules:
                dep_mtimes.append((pcm_dir / f'{imp}.pcm').stat().st_mtime)
        if not selftest_obj.exists() or max(dep_mtimes) > selftest_obj.stat().st_mtime:
            print('  [CXX] tests/selftest.cpp')
            compile_jobs.append((
                [clang, *cxxflags, *warnflags, f'-fprebuilt-module-path={pcm_dir}', '-c', str(selftest_cpp), '-o', str(selftest_obj)],
                'cxx tests/selftest.cpp',
            ))

    pgbench_cpp = repo / 'tests' / 'pg_bench.cpp'
    pgbench_obj = obj_dir / 'tests__pg_bench.cpp.o'
    if args.pg_bench and pgbench_cpp.exists():
        txt = pgbench_cpp.read_text(encoding='utf-8')
        dep_mtimes = [pgbench_cpp.stat().st_mtime, std_pcm.stat().st_mtime]
        for imp in IMPORT_RE.findall(txt):
            if imp in modules:
                dep_mtimes.append((pcm_dir / f'{imp}.pcm').stat().st_mtime)
        if not pgbench_obj.exists() or max(dep_mtimes) > pgbench_obj.stat().st_mtime:
            print('  [CXX] tests/pg_bench.cpp')
            compile_jobs.append((
                [clang, *cxxflags, *warnflags, f'-fprebuilt-module-path={pcm_dir}', '-c', str(pgbench_cpp), '-o', str(pgbench_obj)],
                'cxx tests/pg_bench.cpp',
            ))

    if compile_jobs:
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            futs = [pool.submit(run_cmd, cmd, desc) for cmd, desc in compile_jobs]
            for fut in futs:
                fut.result()

    ldflags = [*link_opt_flags]
    if libcxx_dir:
        ldflags.extend([f'-L{libcxx_dir}', f'-Wl,-rpath,{libcxx_dir}'])

    targets = [
        ('fsusblog-server', 'server_main.cpp'),
        ('fsusblog-cli', 'cli_main.cpp'),
        ('fsusblog-plugin-worker', 'plugin_worker_main.cpp'),
    ]
    link_jobs = []
    for bin_name, main_cpp in targets:
        if main_cpp in entry_mains:
            out_bin = bin_dir / bin_name
            print(f'  [LINK] {out_bin.relative_to(repo)}')
            link_jobs.append((
                [clang, *ldflags, *[str(o) for o in pcm_objs], *[str(o) for o in lib_objs], str(entry_mains[main_cpp]), '-o', str(out_bin)],
                f'link {bin_name}',
            ))

    if build_selftest and selftest_cpp.exists():
        out_bin = bin_dir / 'fsusblog-selftest'
        print(f'  [LINK] {out_bin.relative_to(repo)}')
        link_jobs.append((
            [clang, *ldflags, *[str(o) for o in pcm_objs], *[str(o) for o in lib_objs], str(selftest_obj), '-o', str(out_bin)],
            'link fsusblog-selftest',
        ))

    if args.pg_bench and pgbench_cpp.exists():
        out_bin = bin_dir / 'fsusblog-pgbench'
        print(f'  [LINK] {out_bin.relative_to(repo)}')
        link_jobs.append((
            [clang, *ldflags, *[str(o) for o in pcm_objs], *[str(o) for o in lib_objs], str(pgbench_obj), '-o', str(out_bin)],
            'link fsusblog-pgbench',
        ))

    if link_jobs:
        with ThreadPoolExecutor(max_workers=max(1, min(4, args.jobs))) as pool:
            futs = [pool.submit(run_cmd, cmd, desc) for cmd, desc in link_jobs]
            for fut in futs:
                fut.result()

    if args.run_selftest:
        res = subprocess.run([str(bin_dir / 'fsusblog-selftest')])
        return res.returncode

    return 0


if __name__ == '__main__':
    sys.exit(main())
