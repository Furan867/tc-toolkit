#!python3
"""Check HIR multiply-demand proofs on independent SI fixtures."""

import argparse
from pathlib import Path
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / 'simplexc/build'
ADOPTED = 'gated U64 multiply'
SOURCE = '''def unknown() None {
    store(Ptr 0x18000000040, U64 1)
}
def bump($value: U64) None {
    value += 1
}
def bump_out($value: U32) None {
    value += 1
}
run_sim: while true {
    let left = load(<U64>, Ptr 0x18000000000)
    let right = load(<U64>, Ptr 0x18000000008)
    @before@
    var output_low = U32 71
    var output_high = U32 87
    let both = @product@
    @between@
    let high = U32 (both >> 32)
    let low = U32 both
    let from_product = (U64 high << 32) | U64 low
    let selected = second ? from_product : U64 17
    if first {
        output_low ^= U32 selected
        output_high ^= U32 (selected >> 32)
    }
    store(Ptr 0x18000000030, output_low)
    store(Ptr 0x18000000038, output_high)
    break
}
'''
GUARDS = '''let first = load(<U8>, Ptr 0x18000000010) != 0
    let second = load(<U8>, Ptr 0x18000000011) != 0'''


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def shapes():
    pure = SOURCE.replace('@before@', GUARDS)
    strict = 'store(Ptr 0x18000000020, both)'
    late = SOURCE.replace('@before@', '')
    definitions = 'left * right'

    def case(source=pure, product=definitions, between='', decision=ADOPTED):
        text = source.replace('@product@', product)
        return text.replace('@between@', between), decision

    original_select = 'second ? from_product : U64 17'
    unstable_operand = 'operand lacks a stable reaching version'
    unsupported_join = 'no exclusive local assignment join'
    return {
        'two-readers': case(),
        'false-arm': case(source=pure.replace(
            original_select, 'second ? U64 17 : from_product')),
        'product-chain': case(product='(left * right) * left'),
        'strict-reader': case(between=strict, decision='unconditional reader'),
        'complementary-readers': case(
            source=pure.replace(original_select,
                                'second ? from_product : both'),
            decision=unsupported_join),
        'guarded-store': case(
            source=pure.replace('output_low ^= U32 selected',
                                'store(Ptr 0x18000000030, U32 selected)'),
            decision=unsupported_join),
        'escaped-destination': case(
            source=pure.replace('var output_high = U32 87',
                                'var output_high = U32 87\n'
                                '    bump_out(output_high)'),
            decision=unsupported_join),
        'reader-after-join': case(
            source=pure.replace('    store(Ptr 0x18000000030, output_low)',
                                '    if second { output_low ^= U32 both }\n'
                                '    store(Ptr 0x18000000030, output_low)'),
            decision=unsupported_join),
        'late-guard': case(source=late, between=GUARDS,
                           decision='guard lacks a stable reaching version'),
        'self-dependent-guard': case(
            source=pure.replace('if first {', 'if first || both == 1 {'),
            decision='unconditional reader'),
        'mutated-guard': case(
            source=pure.replace('let second', 'var second'),
            between='second = !second',
            decision='guard lacks a stable reaching version'),
        'mutated-operand': case(source=pure.replace('let left', 'var left'),
                                between='left += 1',
                                decision=unstable_operand),
        'reference-operand': case(source=pure.replace('let left', 'var left'),
                                  between='bump(left)',
                                  decision=unstable_operand),
        'inline-load': case(product='load(<U64>, Ptr 0x18000000000) * right',
                            decision='no supported U64 multiply'),
        'unknown-call': case(
            between='unknown()',
            decision='unknown effect or control in reader region'),
        'no-reader': case(source=pure.replace('U32 (both >> 32)', 'U32 0')
                          .replace('U32 both', 'U32 0'),
                          decision='no observable reader'),
    }


def check_shapes(work):
    for name, (source, expected) in shapes().items():
        si = work / f'{name}.si'
        si.write_text(source, encoding='ascii')
        for mode in ('off', 'on'):
            artifact = work / f'{name}.{mode}.bin'
            command = [BUILD / 'simplexc_cli.exe', '--src', si,
                       '--objs-dir', BUILD / 'objs', '--out', artifact,
                       '--ir-out', work / f'{name}.{mode}.ll']
            if mode == 'on':
                command.append('--multiply-demand')
            result = subprocess.run(command, capture_output=True, check=False,
                                    text=True, encoding='utf-8')
            (work / f'{name}.{mode}.log').write_text(
                result.stdout + result.stderr, encoding='utf-8')
            require(result.returncode == 0, f'{name}.{mode}: {result.stderr}')
        require(expected in result.stderr, f'{name}: {result.stderr}')
        accepted = expected == ADOPTED
        require((ADOPTED in result.stderr) == accepted,
                f'{name}: wrong decision')
        for suffix in ('bin', 'bin.entry', 'bin.stubs', 'll'):
            off = work / f'{name}.off.{suffix}'
            on = work / f'{name}.on.{suffix}'
            if suffix == 'bin.stubs' and not off.exists() and not on.exists():
                continue
            if not accepted:
                require(off.read_bytes() == on.read_bytes(),
                        f'{name}: rejected candidate changed {suffix}')
        if accepted:
            off_ir = (work / f'{name}.off.ll').read_text(encoding='utf-8')
            on_ir = (work / f'{name}.on.ll').read_text(encoding='utf-8')
            require(off_ir.index('mul i64') < off_ir.index('br i1 %')
                    and on_ir.index('mul i64') > on_ir.index('br i1 %'),
                    f'{name}: multiply did not move into a conditional block')
        print(f'{name}: {expected}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    try:
        args.work.mkdir(parents=True, exist_ok=True)
        check_shapes(args.work.resolve())
    except (OSError, ValueError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
