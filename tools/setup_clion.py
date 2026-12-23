#!/usr/bin/env python3
"""Generate reproducible, gitignored CLion run/build/debug configurations under .idea/runConfigurations/."""
from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import subprocess
import sys
from xml.sax.saxutils import quoteattr

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def detect_llvm_tools() -> tuple[str | None, str | None]:
    """Locate the matching clang++ and clangd pair used by tools/build.py."""
    tools_dir = str(REPO_ROOT / "tools")
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    clang: str | None = None
    try:
        import build as build_mod  # type: ignore[import-not-found]

        clang, _, _ = build_mod.find_clang_and_std()
    except Exception:
        clang = shutil.which("clang++")

    clangd: str | None = None
    if clang:
        sibling = pathlib.Path(clang).parent / "clangd"
        if sibling.is_file():
            clangd = str(sibling)
    if not clangd:
        for cand in (
            "/opt/homebrew/opt/llvm/bin/clangd",
            "/usr/local/opt/llvm/bin/clangd",
            "clangd-22",
            "clangd-21",
            "clangd-20",
            "clangd-19",
            "clangd",
        ):
            if "/" in cand:
                if pathlib.Path(cand).is_file():
                    clangd = cand
                    break
            else:
                found = shutil.which(cand)
                if found:
                    clangd = found
                    break
    return clang, clangd


def sh_config_xml(name: str, command: str) -> str:
    return (
        '<component name="ProjectRunConfigurationManager">\n'
        f'  <configuration default="false" name={quoteattr(name)} type="ShConfigurationType">\n'
        f'    <option name="SCRIPT_TEXT" value={quoteattr(command)} />\n'
        '    <option name="INDEPENDENT_SCRIPT_PATH" value="true" />\n'
        '    <option name="SCRIPT_PATH" value="" />\n'
        '    <option name="SCRIPT_OPTIONS" value="" />\n'
        '    <option name="INDEPENDENT_SCRIPT_WORKING_DIRECTORY" value="true" />\n'
        '    <option name="SCRIPT_WORKING_DIRECTORY" value="$PROJECT_DIR$" />\n'
        '    <option name="INDEPENDENT_INTERPRETER_PATH" value="true" />\n'
        '    <option name="INTERPRETER_PATH" value="/bin/sh" />\n'
        '    <option name="INTERPRETER_OPTIONS" value="" />\n'
        '    <option name="EXECUTE_IN_TERMINAL" value="false" />\n'
        '    <option name="EXECUTE_SCRIPT_FILE" value="false" />\n'
        '    <envs />\n'
        '    <method v="2" />\n'
        '  </configuration>\n'
        '</component>\n'
    )


def app_config_xml(name: str, binary_rel: str, build_cfg_name: str, program_args: str = "") -> str:
    params_attr = f' PROGRAM_PARAMETERS={quoteattr(program_args)}' if program_args else ""
    return (
        '<component name="ProjectRunConfigurationManager">\n'
        f'  <configuration default="false" name={quoteattr(name)} '
        'type="CLionExternalRunConfiguration" factoryName="Application" '
        'REDIRECT_INPUT="false" ELEVATE="false" USE_EXTERNAL_CONSOLE="false" '
        'EMULATE_TERMINAL="false" PASS_PARENT_ENVS_2="true" '
        f'PROJECT_NAME="FsusBlog" TARGET_NAME="" CONFIG_NAME="" '
        f'RUN_PATH={quoteattr(f"$PROJECT_DIR$/{binary_rel}")} '
        'WORKING_DIR="file://$PROJECT_DIR$"'
        f'{params_attr}>\n'
        '    <method v="2">\n'
        f'      <option name="RunConfigurationTask" enabled="true" '
        f'run_configuration_name={quoteattr(build_cfg_name)} '
        'run_configuration_type="ShConfigurationType" />\n'
        '    </method>\n'
        '  </configuration>\n'
        '</component>\n'
    )


def build_configs(mode: str) -> list[tuple[str, str]]:
    mode_flag = "--debug " if mode == "debug" else "--no-lto "
    mode_label = "Debug" if mode == "debug" else "Release no-LTO"
    py = "python3"

    build_prod = f"Build prod ({mode_label})"
    build_native_tests = f"Build native-tests ({mode_label})"
    build_pg_tests = f"Build pg-tests ({mode_label})"
    build_bench = f"Build bench ({mode_label})"
    build_all = f"Build all ({mode_label})"
    refresh_compdb = f"Refresh compile_commands.json ({mode_label})"

    return [
        ("Build_prod.xml", sh_config_xml(build_prod, f"{py} tools/build.py {mode_flag}--targets prod --compdb")),
        ("Build_native_tests.xml", sh_config_xml(build_native_tests, f"{py} tools/build.py {mode_flag}--targets native-tests --compdb")),
        ("Build_pg_tests.xml", sh_config_xml(build_pg_tests, f"{py} tools/build.py {mode_flag}--targets pg-tests --compdb")),
        ("Build_bench.xml", sh_config_xml(build_bench, f"{py} tools/build.py {mode_flag}--targets bench --compdb")),
        ("Build_all.xml", sh_config_xml(build_all, f"{py} tools/build.py {mode_flag}--targets all --compdb")),
        ("Refresh_compile_commands.xml", sh_config_xml(refresh_compdb, f"{py} tools/build.py {mode_flag}--compdb")),
        ("Run_fsusblog_server.xml", app_config_xml("fsusblog-server", "build/bin/fsusblog-server", build_prod)),
        ("Run_fsusblog_cli.xml", app_config_xml("fsusblog-cli", "build/bin/fsusblog-cli", build_prod)),
        ("Run_fsusblog_plugin_worker.xml", app_config_xml("fsusblog-plugin-worker", "build/bin/fsusblog-plugin-worker", build_prod)),
        ("Run_fsusblog_test_native.xml", app_config_xml("fsusblog-test-native", "build/bin/fsusblog-test-native", build_native_tests)),
        ("Run_fsusblog_test_pg.xml", app_config_xml("fsusblog-test-pg", "build/bin/fsusblog-test-pg", build_pg_tests)),
        ("Run_fsusblog_bench_native.xml", app_config_xml("fsusblog-bench-native", "build/bin/fsusblog-bench-native", build_bench)),
        ("Run_fsusblog_bench_pg.xml", app_config_xml("fsusblog-bench-pg", "build/bin/fsusblog-bench-pg", build_bench)),
    ]


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate gitignored CLion run/build/debug configurations under .idea/runConfigurations/.")
    ap.add_argument("--mode", choices=("debug", "release"), default="debug", help="Default build mode for generated configurations (default: debug)")
    ap.add_argument("--refresh-compdb", action="store_true", help="Also run tools/build.py --compdb to regenerate compile_commands.json")
    ap.add_argument("--dry-run", action="store_true", help="Print planned actions without writing files")
    args = ap.parse_args()

    out_dir = REPO_ROOT / ".idea" / "runConfigurations"
    configs = build_configs(args.mode)

    if args.dry_run:
        print(f"Would write {len(configs)} files under {out_dir.relative_to(REPO_ROOT)}:")
        for fname, _ in configs:
            print(f"  - {out_dir.relative_to(REPO_ROOT) / fname}")
    else:
        out_dir.mkdir(parents=True, exist_ok=True)
        for fname, content in configs:
            (out_dir / fname).write_text(content, encoding="utf-8")
        print(f"Wrote {len(configs)} CLion run configurations into {out_dir.relative_to(REPO_ROOT)} (mode={args.mode}).")

    compdb_path = REPO_ROOT / "compile_commands.json"
    if (args.refresh_compdb or not compdb_path.exists()) and not args.dry_run:
        cmd = [sys.executable, str(REPO_ROOT / "tools" / "build.py")]
        if args.mode == "debug":
            cmd.append("--debug")
        else:
            cmd.append("--no-lto")
        cmd.append("--compdb")
        res = subprocess.run(cmd, cwd=str(REPO_ROOT))
        if res.returncode != 0:
            return res.returncode

    clang, clangd = detect_llvm_tools()
    mode_flag = "--debug " if args.mode == "debug" else "--no-lto "
    print("\nNext steps in CLion (IDE-level settings that do not live in .idea/):")
    print("  1. Open compile_commands.json as a project (File -> Open -> compile_commands.json -> Open as Project).")
    if clangd:
        print(f"  2. Set Settings -> Languages & Frameworks -> C/C++ -> Clangd custom binary to: {clangd}")
    else:
        print("  2. Set Settings -> Languages & Frameworks -> C/C++ -> Clangd custom binary to the LLVM clangd matching your clang++.")
    if clang:
        print(f"     Recommended clangd flag: --query-driver={clang}")
    print(f"  3. Precompile PCMs matching this mode: python3 tools/build.py {mode_flag}--targets all --compdb")
    if os.environ.get("CLION_SKIP_HINTS") != "1":
        print("     (Run/Debug configs automatically invoke the matching Build configuration before launch.)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
