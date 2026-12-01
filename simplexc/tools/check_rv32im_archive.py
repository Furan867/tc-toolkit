#!python3
"""复跑 RV32IM request 2 的五拍离线状态，支持仅替换 run 发射段的 SI。"""

from __future__ import annotations

import argparse
from contextlib import redirect_stderr, redirect_stdout
import ctypes
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import time

from check_counter_archive import compile_simplexc, require
from services import si_archive
from services.bench_evidence import canonical_source

PROGRAM_ID = '7069020504170261741'
DEVICE_ID = '1757052846952780449'
REGISTER_ID = '4620396928043218538'
UNBOUND_ID = '1048903186848218403'
IMAGE_SHA = {
    PROGRAM_ID: '280e00e2f6b963d0ed95157b357da605465e74a3bb39950b9595a9d8197c47a9',
    DEVICE_ID: 'eaaf4e1944984f6c053345c6d0fa56a7fe209cd78bb8a226866f9eac7dc88ec2',
    UNBOUND_ID: '6c85fcdf5f4864347d5c622e07be6542ffad6bb4dc92c6441648e59a8a8598a0',
}
BOARD_SHA = 'f9dd5691dbf5b55d15d59a9da501ce98a52b97b788912069512a20222a580cd8'
PC_OFFSET = 3239
FETCH_OFFSET = 2914
NEXT_PC_OFFSET = 3271
PC_MASK = 0x07FFFFFF
GAME_EXE = Path('game/Turing Complete.exe')
HOST_DLL = Path('game/compile_real.dll')
COMMIT_TARGETS = {'archive': 262143, 'diagnostic': 17}

# ADDI x8,x0,0; AUIPC x2,0xa5; ADDI x2,x2,-4; JAL x1,+0x85d8; ADDI x2,x2,-16.
# Target 0 commits the instruction at cycle -1.
EXPECTED_TICKS = (
    (0x80000000, 0x00000413, 0x80000004, 0, 0),
    (0x80000004, 0x000A5117, 0x80000008, 0, 0x800A5004),
    (0x80000008, 0xFFC10113, 0x8000000C, 0, 0x800A5000),
    (0x8000000C, 0x5D8080EF, 0x800085E4, 0x80000010, 0x800A5000),
    (0x800085E4, 0xFF010113, 0x800085E8, 0x80000010, 0x800A4FF0),
)


def emit(phase: str, **record) -> None:
    print(json.dumps({'phase': phase, **record}, ensure_ascii=False, sort_keys=True), flush=True)


def file_sha(path: Path) -> str:
    with path.open('rb') as file:
        return hashlib.file_digest(file, 'sha256').hexdigest()


def asset_path(root: Path, target: str | Path) -> Path:
    path = (root / target).resolve()
    require(path.is_relative_to(root), f'资产逸出资产根：{target}')
    return path


def verify_asset(root: Path, item: dict, expected: str | None = None) -> Path:
    path = asset_path(root, item['target'])
    digest = file_sha(path)
    require(digest == item['sha256'] and (expected is None or digest == expected),
            f'资产 SHA-256 不符：{path}')
    return path


def read_images(root: Path, archive: si_archive.RunArchive) -> dict[str, bytes]:
    plan = json.loads(si_archive.read_file(asset_path(root, 'plan.json'), si_archive.LOG_LIMIT))
    verify_asset(root, plan['board'], BOARD_SHA)
    require(verify_asset(root, plan['exe'], archive.exe_sha256) == root / GAME_EXE,
            '游戏 exe 路径与宿主配置不符')
    require(plan['compiler']['sha256'] == archive.compiler_sha256
            == file_sha(asset_path(root, HOST_DLL)), '宿主原厂 DLL SHA-256 不符')
    expected = verify_asset(root, plan['expected_source'])
    require(canonical_source(si_archive.read_file(expected, si_archive.FILE_LIMIT))
            == canonical_source(archive.source), '资产 SI 与归档规范化源码不符')
    for item in plan['runtime']:
        verify_asset(root, item)
    images = {}
    image_paths = {}
    for item in plan['assets']:
        path = verify_asset(root, item)
        if path.parent.name != 'sandbox' or path.suffix != '.bin':
            continue
        ident = path.stem
        image = si_archive.read_file(path, si_archive.FILE_LIMIT)
        require(ident not in images and si_archive.sha(image) == IMAGE_SHA.get(ident),
                f'镜像与已核程序资产不符：{path}')
        images[ident] = image
        image_paths[ident] = path
    require(images.keys() == IMAGE_SHA.keys(), '归档 sandbox 镜像集合不符')
    program = plan['program']
    require((str(program['memory_id']), program['pc_offset'],
             program['instruction_offset'], program['pc_mask'])
            == (PROGRAM_ID, PC_OFFSET, FETCH_OFFSET, PC_MASK), '归档程序状态绑定不符')
    require(verify_asset(root, program['image'], IMAGE_SHA[PROGRAM_ID]) == image_paths[PROGRAM_ID],
            '归档程序指向不同的 RAM 镜像')
    return images


def check_candidate(source: bytes, run_span: tuple[int, int], candidate: bytes) -> None:
    start, stop = run_span
    prefix, suffix = source[:start], source[stop:]
    require(len(candidate) >= len(prefix) + len(suffix)
            and candidate.startswith(prefix) and candidate.endswith(suffix),
            '候选必须逐字节保留归档 run 发射段之外的源码')


def wait_reset(sim, host) -> None:
    deadline = time.monotonic() + sim.budget
    cycle_address = sim.state + sim.ST['sim_cycle'] * 8
    while sim.alive() and time.monotonic() < deadline:
        if sim.detours.pacing['Sleep'] and host.rd_u64(cycle_address) == (1 << 64) - 1:
            return
        time.sleep(0.001)
    raise ValueError('宿主复位后未进入命令轮询')


def read32(address: int) -> int:
    return ctypes.c_uint32.from_address(address).value


def hex_words(words) -> list[str]:
    return [f'0x{word:08x}' for word in words]


def diagnostic_rom() -> tuple[bytes, tuple[int, ...]]:
    def addi(rd, value):
        return ((value & 0xfff) << 20) | (rd << 7) | 0x13

    def reg_op(rd, rs1, rs2, funct3, funct7=1):
        return ((funct7 << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12)
                | (rd << 7) | 0x33)

    words = (addi(1, 13), addi(2, 5), addi(3, 3), reg_op(4, 1, 2, 4),
             reg_op(5, 1, 2, 6), reg_op(6, 1, 3, 0, 0), reg_op(7, 1, 3, 4),
             reg_op(8, 1, 3, 6), addi(9, -13), reg_op(10, 9, 3, 4),
             reg_op(11, 9, 3, 6), reg_op(12, 9, 3, 5), reg_op(13, 9, 3, 7),
             reg_op(14, 9, 0, 4), reg_op(15, 9, 0, 6), reg_op(16, 1, 3, 4),
             reg_op(17, 1, 3, 6), 0x0000006f)
    mask = 0xffffffff
    expected = (2, 3, 16, 4, 1, -13, -4, -1, (mask - 12) // 3, (mask - 12) % 3,
                -1, -13, 4, 1)
    return struct.pack(f'<{len(words)}I', *words), tuple(value & mask for value in expected)


def replay_commit(sim, window, state, registers):
    target = COMMIT_TARGETS[window]
    snap = sim.tick(target)
    require(snap['reason'] == 'ok' and snap['alive'] and snap['stabilized']
            and snap['sim_cycle'] == snap['sim_target_cycle'] == target
            and snap['sim_last_command_id'] == 1
            and snap['sim_running'] == snap['sim_test_result'] == 0,
            f'{window} 在目标拍 {target} 未提交')
    observed = [read32(state + offset) for offset in (PC_OFFSET, FETCH_OFFSET, NEXT_PC_OFFSET)]
    regs = struct.unpack('<32I', ctypes.string_at(registers, 128))[::-1]
    regions = snap['regions']
    require(regions is not None and len(regions) == 7, f'{window} 的映射区摘要数不符')
    if window == 'diagnostic':
        _, expected = diagnostic_rom()
        require(regs[4:18] == expected, f'诊断 ROM 商余及寄存器不符：{regs}')
        require(observed == [0x80000044, 0x0000006f, 0x80000044],
                f'诊断 ROM 未提交到最后一条 JAL：{hex_words(observed)}')
    emit('commit', target=target, command=1, pc_fetch_next=hex_words(observed))
    emit('outputs', regs=regs, region_sha256=regions)


def replay(work: Path, game: Path, name: str, omit_program: bool,
           commit_window: str | None = None) -> None:
    program = work / f'{name}.si'
    source_sha = file_sha(program)
    blob_path = work / f'{name}.bin'
    with (work / f'{name}.compile.log').open('w', encoding='utf-8') as log:
        with redirect_stdout(log), redirect_stderr(log):
            blob, entry, stubs = compile_simplexc(program, blob_path, source_sha)
    require(int.from_bytes(blob[:8], 'little') == (len(blob) | (1 << 62))
            and 0 <= entry < len(blob) - 8, 'simplexc 产物头或入口不符')

    os.environ['TC_GAME_DIR'] = str(game)
    from simplexc.tools.host import host

    dll = Path(host.DLL_PATH)
    require(dll == game / HOST_DLL.name and file_sha(dll) == si_archive.COMPILER_SHA,
            '宿主原厂 DLL 路径或 SHA-256 不符')
    emit('load', host_pid=os.getpid(), source_sha256=source_sha,
         blob_sha256=si_archive.sha(blob), entry=hex(entry), stubs_sha256=file_sha(Path(stubs)),
         host_dll_sha256=si_archive.COMPILER_SHA)
    # Candidate run bytes must not determine the host's address bounds or reset layout.
    spec = host.simspec.SimSpec.parse(work / 'original.si')
    addresses = dict(spec.scalars)
    images = {
        ident: si_archive.read_file(work / f'{ident}.bin', si_archive.FILE_LIMIT)
        for ident in IMAGE_SHA if f'RESET_DATA_{ident}' in addresses
    }
    require(images.keys() == {PROGRAM_ID, DEVICE_ID}, '镜像与归档复位对象不符')
    for ident, image in images.items():
        require(any(image) and si_archive.sha(image) == IMAGE_SHA[ident],
                f'播种镜像与已核资产不符：{ident}')

    image_sha = dict(IMAGE_SHA)
    if commit_window == 'diagnostic':
        program_rom, _ = diagnostic_rom()
        images[PROGRAM_ID] = program_rom
        image_sha[PROGRAM_ID] = si_archive.sha(program_rom)
    sim = host.Host(spec, blob, entry, budget=15 if commit_window else 8, stub_path=stubs)

    def mapped(address: int, size: int) -> bool:
        return any(lo <= address and address + size <= lo + span for lo, span in sim.regions)

    def seed_reset_data() -> None:
        for ident, image in images.items():
            label = f'RESET_DATA_{ident}'
            address = addresses[label]
            require(any(n == label and lo <= address and address + len(image) <= lo + size
                        for n, lo, size in spec.reset_data_blocks),
                    f'镜像超出复位拷贝范围：{ident}')
            require(mapped(address, len(image)), f'镜像超出复位区映射：{ident}')
            if not (omit_program and ident == PROGRAM_ID):
                ctypes.memmove(address, image, len(image))

    sim._seed_reset_data = seed_reset_data
    host.install_veh(lambda: sim.code_alloc, lambda: sim.dll_base)
    sim.setup()
    try:
        run_checks(sim, host, addresses, images, image_sha, mapped, commit_window)
    finally:
        closed = sim.close()
        emit('close', result=closed)
    require(closed == 'exited_clean', '离线线程未正常退出')


def run_checks(sim, host, addresses, images, image_sha, mapped, commit_window):
    wait_reset(sim, host)
    require(sim.cmd_id == 0, 'RAM 核验前宿主已发送命令')
    for ident, image in images.items():
        active_address = addresses[f'DATA_{ident}']
        require(mapped(active_address, len(image)), f'镜像超出活动区映射：{ident}')
        reset = ctypes.string_at(addresses[f'RESET_DATA_{ident}'], len(image))
        active = ctypes.string_at(active_address, len(image))
        emit('ram', memory_id=ident, size=len(image), expected=image_sha[ident],
             reset=si_archive.sha(reset), active=si_archive.sha(active), commands=sim.cmd_id)
        require(reset == image and active == image,
                f'首条 run 前 RAM 身份不符：{ident}')
    halt_count = ctypes.c_uint16.from_address(addresses[f'SETTINGS_{DEVICE_ID}']).value
    require(halt_count == 0, '设备 halt 表非空')
    state = addresses['SIMULATION_STATE']
    registers = addresses[f'DATA_{REGISTER_ID}']
    ra_address, sp_address = registers + 120, registers + 116
    initial = (read32(state + PC_OFFSET), read32(state + NEXT_PC_OFFSET),
               read32(ra_address), read32(sp_address))
    require(initial == (0, 0, 0, 0), '复位后 PC 或寄存器初值不符')
    emit('ready', cycle=-1, halt_count=halt_count, seeded=sorted(images),
         unbound=sorted(IMAGE_SHA.keys() - images.keys()), initial_pc_next_ra_sp=hex_words(initial),
         speed=host.rd_u64(sim.cmd_block + sim.CTL['ctl_cycle_speed_ms'] * 8))

    if commit_window:
        require(ctypes.string_at(registers, 128) == bytes(128), '复位后寄存器初值不符')
        replay_commit(sim, commit_window, state, registers)
        return
    for target, expected in enumerate(EXPECTED_TICKS):
        pc, instruction, *_ = expected
        image_word = struct.unpack_from('<I', images[PROGRAM_ID], pc & PC_MASK)[0]
        require(image_word == instruction, f'已核程序在 {pc:#x} 的指令字不符')
        snap = sim.tick(target)
        observed = tuple(read32(state + offset) for offset in
                         (PC_OFFSET, FETCH_OFFSET, NEXT_PC_OFFSET))
        observed += (read32(ra_address), read32(sp_address))
        emit('tick', target=target, cycle=snap['sim_cycle'],
             target_cycle=snap['sim_target_cycle'], command=snap['sim_last_command_id'],
             running=snap['sim_running'], result=snap['sim_test_result'], alive=snap['alive'],
             stabilized=snap['stabilized'], reason=snap['reason'],
             pc_fetch_next=hex_words(observed[:3]), ra_sp=hex_words(observed[3:]),
             extern=snap['extern'])
        require(snap['reason'] == 'ok' and snap['alive'] and snap['stabilized']
                and snap['sim_cycle'] == snap['sim_target_cycle'] == target
                and snap['sim_last_command_id'] == target + 1
                and snap['sim_running'] == snap['sim_test_result'] == 0,
                f'第 {target} 拍的 run 未提交')
        require(observed == expected,
                f'第 {target} 拍状态不符，期望 {hex_words(expected)}，实测 {hex_words(observed)}')
        require(not snap['extern'], f'第 {target} 拍出现意外外部回调')


def run_arm(work: Path, game: Path, name: str, omit_program: bool,
            commit_window: str | None = None) -> list[dict]:
    transcript = work / f'{name}.jsonl'
    error_log = work / f'{name}.host.log'
    command = [sys.executable, '-B', '-u', Path(__file__).resolve(),
               '--work', work, '--execute', game, name]
    if omit_program:
        command.append('--omit-program')
    if commit_window:
        command.extend(('--commit-window', commit_window))
    with transcript.open('w', encoding='utf-8') as output:
        with error_log.open('w', encoding='utf-8') as errors:
            result = subprocess.run(command, cwd=work, stdout=output, stderr=errors, timeout=90,
                                    env={**os.environ, 'PYTHONIOENCODING': 'utf-8'})
    require(result.returncode == 0,
            f'{name} 退出 {result.returncode}，见 {transcript}、{error_log} 和编译日志')
    rows = [json.loads(line) for line in transcript.read_text(encoding='utf-8').splitlines()]
    if commit_window:
        visible = [row for row in rows if row['phase'] in ('commit', 'outputs')]
        require([row['phase'] for row in visible] == ['commit', 'outputs'],
                f'{name} 的长窗记录不完整')
        return visible
    ticks = [row for row in rows if row['phase'] == 'tick']
    require(len(ticks) == len(EXPECTED_TICKS), f'{name} 的逐拍记录数不符')
    return ticks


def check_archive(asset_root: Path, archive_path: Path, work: Path, candidate: Path | None,
                  omit_program: bool, commit_window: str | None = None) -> None:
    if commit_window:
        require(candidate is not None and not omit_program,
                '--commit-window 需要 --candidate，不能与 --omit-program 同用')
    require(not any(work.is_relative_to(path) for path in (asset_root, archive_path)),
            '输出目录须位于只读资产及归档目录之外')
    archive = si_archive.export_run_archive(archive_path, board='rv32im', request_index=2)
    candidate_source = None
    if candidate is not None:
        candidate_source = si_archive.read_file(candidate, si_archive.FILE_LIMIT)
        check_candidate(archive.source, archive.run_span, candidate_source)
    images = read_images(asset_root, archive)
    work.mkdir(parents=True, exist_ok=False)
    (work / 'original.si').write_bytes(archive.source)
    for ident in (PROGRAM_ID, DEVICE_ID):
        (work / f'{ident}.bin').write_bytes(images[ident])
    identity = {
        'asset_root': str(asset_root), 'archive': str(archive_path),
        'request': archive.request_index, 'session': archive.session_id, 'archive_pid': archive.pid,
        'source_sha256': archive.source_sha256, 'exe_sha256': archive.exe_sha256,
        'host_dll_sha256': archive.compiler_sha256, 'board_sha256': BOARD_SHA,
        'refresh_span': archive.refresh_span, 'run_span': archive.run_span,
        'records': len(archive.records), 'pins': len(archive.ports), 'images': IMAGE_SHA,
        'commit_window': commit_window,
        'candidate': str(candidate) if candidate is not None else None,
        'candidate_sha256': (si_archive.sha(candidate_source)
                             if candidate_source is not None else None),
    }
    (work / 'identity.json').write_text(json.dumps(identity, indent=2) + '\n', encoding='utf-8')
    game = asset_root / GAME_EXE.parent
    original = run_arm(work, game, 'original', omit_program and candidate_source is None,
                       commit_window)
    if candidate_source is not None:
        (work / 'candidate.si').write_bytes(candidate_source)
        actual = run_arm(work, game, 'candidate', omit_program, commit_window)
        for reference, observed in zip(original, actual, strict=True):
            require(observed == reference, f'候选与归档输出不符：{reference} != {observed}')
        if not commit_window:
            print('PASS 候选与归档的五拍输出一致')
    if commit_window:
        print(f'PASS {commit_window} {COMMIT_TARGETS[commit_window] + 1} 拍，提交及状态对照一致')
    else:
        print('PASS RV32IM request 2 前五拍均符合指令推导')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--asset-root', type=Path, help='含 plan.json、game、home 的只读资产目录')
    parser.add_argument('--archive', type=Path, help='离线 request 2 归档目录')
    parser.add_argument('--work', type=Path, required=True, help='新建的输出目录')
    parser.add_argument('--candidate', type=Path, help='完整候选 SI，仅 run 发射段可变')
    parser.add_argument('--omit-program', action='store_true', help='负例，省略主 RAM 播种')
    parser.add_argument('--commit-window', choices=COMMIT_TARGETS, help='整板归档 RAM 或诊断 ROM 长窗')
    parser.add_argument('--execute', nargs=2, metavar=('GAME', 'ARM'), help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.commit_window and (args.omit_program or not (args.candidate or args.execute)):
        parser.error('--commit-window 需要 --candidate，不能与 --omit-program 同用')
    try:
        work = args.work.resolve()
        if args.execute:
            game, arm = args.execute
            require(arm in ('original', 'candidate'), '无效回放臂')
            replay(work, Path(game), arm, args.omit_program, args.commit_window)
        elif args.asset_root is not None and args.archive is not None:
            candidate = args.candidate.resolve() if args.candidate is not None else None
            check_archive(args.asset_root.resolve(), args.archive.resolve(), work, candidate,
                          args.omit_program, args.commit_window)
        else:
            parser.error('需要 --asset-root 和 --archive')
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as exc:
        if args.execute:
            emit('rejected', reason=str(exc))
        print(f'FAIL RV32IM {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
