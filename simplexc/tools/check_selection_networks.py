#!python3
"""Check selection-network proof outcomes and run both fixed-O2 artifacts."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "simplexc/sema/testdata/selection_networks.si"
HOST = ROOT / "simplexc/tools/selection_networks_host.cc"
EXPECTED = {
    "read_port drivers=3 dispatches=1 sunk=2 settled=1",
    "bit_switch drivers=2 dispatches=1 sunk=0 settled=1",
    "partial drivers=3 dispatches=1 sunk=0 settled=0",
}


def run(command, log):
    result = subprocess.run(command, cwd=ROOT, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, check=False, timeout=60)
    log.write_bytes(result.stdout)
    if result.returncode:
        raise ValueError(f"{command[0]} failed with {result.returncode}, see {log}")
    return result.stdout.decode("utf-8", errors="replace")


def check(cli, work):
    work.mkdir()
    for enabled in (False, True):
        arm = "enabled" if enabled else "default"
        obj = work / f"{arm}.obj"
        exe = work / f"{arm}.exe"
        options = ["--selection-networks"] if enabled else []
        log = work / f"{arm}.compile.log"
        messages = run([cli, "--src", FIXTURE, "--obj-out", obj,
                        "--out", work / f"{arm}.bin", *options], log)
        decisions = {line.split(".si:", 1)[1].split(" ", 1)[1]
                     for line in messages.splitlines()
                     if line.startswith("[selection-networks] ") and ".si:" in line}
        if decisions != (EXPECTED if enabled else set()):
            raise ValueError(f"unexpected selection-network decisions, see {log}")
        run(["g++", "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic",
             "-Werror", HOST, obj, "-o", exe], work / f"{arm}.link.log")
        print(f"{arm}: {run([exe], work / f'{arm}.run.log').strip()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path,
                        default=ROOT / "simplexc/build/simplexc_cli.exe")
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    try:
        check(args.cli.resolve(), args.work.resolve())
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        print(f"FAIL {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
