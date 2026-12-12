"""Integration: python3 test/debugger_smoke.py gdb|lldb build/coro_debug [debugger-path] [--core]."""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile


script = Path(__file__).resolve().parents[1] / "tools/debugger/coro_debug.py"


def run_commands(options, commands, core=None):
    debugger = options.debugger or options.kind
    if options.kind == "gdb":
        args = [debugger, "-nx", "-batch", options.executable]
        if core:
            args.extend(["-c", str(core)])
        option = "-ex"
    else:
        args = [debugger, "--no-lldbinit", "-b"]
        # Mach-O cores identify the original image. Adding it again can duplicate sections.
        args.extend(["-c", str(core)] if core else [options.executable])
        option = "-o"
    for command in commands:
        args.extend([option, command])
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60)
    print(result.stdout)
    if result.returncode:
        raise SystemExit(result.returncode)
    return result.stdout


def extract_leaf_id(output):
    for name in ("debug_leaf", "debug_middle", "debug_root"):
        pattern = r"^id:(\d+) frame=0x[0-9a-f]+ \[live\].*%s.*coro_debug\.cpp:\d+" % name
        match = re.search(pattern, output, re.MULTILINE)
        if not match:
            raise SystemExit("missing live coroutine in coro-list: " + name)
        if name == "debug_leaf":
            leaf_id = int(match.group(1))
    return leaf_id


def check_chain(output, context):
    for depth, name in enumerate(["debug_leaf", "debug_middle", "debug_root"]):
        pattern = r"#%d id:\d+ frame=0x[0-9a-f]+ \[live\].*%s.*coro_debug\.cpp:\d+" % (depth, name)
        if not re.search(pattern, output):
            raise SystemExit("missing async frame (%s): %s" % (context, name))


def check_stack_sections(output, context, kind):
    if kind == "gdb":
        marker_c = "---coro-lang-c---"
        marker_auto = "---coro-lang-auto---"
        marker_end = "---coro-lang-end---"
        idx_c = output.find(marker_c)
        idx_auto = output.find(marker_auto)
        idx_end = output.find(marker_end)
        if idx_c == -1 or idx_auto == -1 or idx_end == -1 or not (idx_c < idx_auto < idx_end):
            raise SystemExit("missing GDB language section markers (%s)" % context)
        section_c = output[idx_c + len(marker_c):idx_auto]
        section_auto = output[idx_auto + len(marker_auto):idx_end]
        extract_leaf_id(section_c)
        check_chain(section_c, context + " language=c")
        extract_leaf_id(section_auto)
        check_chain(section_auto, context + " language=auto")
    else:
        extract_leaf_id(output)
        check_chain(output, context)


def build_stack_commands(leaf_id, kind):
    base = ["coro-list", "coro-bt id:%d" % leaf_id]
    if kind == "gdb":
        # A stop in C code must not prevent lookup of the C++ registry symbols.
        return [
            "echo ---coro-lang-c---\\n",
            "set language c",
            *base,
            "echo ---coro-lang-auto---\\n",
            "set language auto",
            *base,
            "echo ---coro-lang-end---\\n",
        ]
    return base


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=["gdb", "lldb"])
    parser.add_argument("executable")
    parser.add_argument("debugger", nargs="?")
    parser.add_argument("--core", action="store_true", help="also save and inspect a core dump")
    options = parser.parse_args()

    if options.kind == "gdb":
        load = "source %s" % script
        stop = "break coro_debug_checkpoint"
        save = "generate-core-file"
    else:
        load = 'command script import "%s"' % script
        stop = "breakpoint set -n coro_debug_checkpoint"
        save = "process save-core"

    expected_exit = "exited normally" if options.kind == "gdb" else "exited with status = 0"

    with tempfile.TemporaryDirectory(prefix="coro-debug-") as directory:
        core = Path(directory) / "fixture.core"
        # First stop: discover the live debug_leaf coroutine ID via coro-list (and capture core if requested).
        discover_commands = [load, stop, "run", "coro-list"]
        if options.core:
            discover_commands.append(("%s %s" if options.kind == "gdb" else '%s "%s"') % (save, core))
        discover_commands.append("continue")
        discover_output = run_commands(options, discover_commands)
        leaf_id = extract_leaf_id(discover_output)
        if expected_exit not in discover_output:
            raise SystemExit("fixture did not exit normally during discovery")

        # Second stop: verify coro-list and coro-bt on the live process using the discovered ID.
        stack_commands = build_stack_commands(leaf_id, options.kind)
        live_output = run_commands(options, [load, stop, "run", *stack_commands, "continue"])
        check_stack_sections(live_output, "live", options.kind)
        if expected_exit not in live_output:
            raise SystemExit("fixture did not exit normally")

        if options.core:
            core_output = run_commands(options, [load, *stack_commands], core)
            check_stack_sections(core_output, "core", options.kind)
    print("Debugger async stack smoke test passed.")


if __name__ == "__main__":
    main()
