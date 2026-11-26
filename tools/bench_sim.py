#!python3
"""Inspect a proposed isolated Turing Complete benchmark run."""

import argparse
import json
from pathlib import Path
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from libs.paths import tmp_dir
from services.bench_sim import BenchError, make_plan, run_directory


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    plan_parser = commands.add_parser('plan', help='核对用例并显示私有启动计划，不写文件')
    plan_parser.add_argument('--case', type=Path, required=True, help='用例 JSON')
    plan_parser.add_argument('--label', required=True, help='唯一运行名')
    args = parser.parse_args(argv)
    try:
        root = tmp_dir() / 'bench-sim'
        plan = make_plan(args.case, run_directory(root, args.label))
        print(json.dumps(plan.describe(), ensure_ascii=False, indent=2))
    except (BenchError, OSError) as problem:
        print(f'bench_sim: {problem}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    raise SystemExit(main())
