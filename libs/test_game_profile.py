#!python3
"""`game_profile` 的单测：PE 头字段的取法 + `profile_id` 的算法。

用内存里现拼的最小 PE（只填被读的那几个字段），不碰游戏目录 —— `profile_id` 是
C 侧将来要复算的接口，它的「排序 + 模块名进哈希」两条必须钉住。
"""
from __future__ import annotations

import pathlib
import struct
import tempfile
import unittest

# `import libs.x as x` 而不是 `from libs import x`：pi-lens 只按 `libs/__init__.py`
# 里有没有这个名字判子模块，后者会被报成「未知符号」。
import libs.game_profile as game_profile

_E_LFANEW = 0x80
_PE32 = 0x10B
_PE32_PLUS = 0x20B


def fake_pe(magic: int, image_base: int, size_of_image: int,
            time_date_stamp: int, checksum: int) -> bytes:
    """够 `read_pe_header` 读的最小 PE：MZ + e_lfanew + COFF + optional 头。"""
    data = bytearray(_E_LFANEW + 4 + 20 + 112)
    data[0:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, _E_LFANEW)
    data[_E_LFANEW:_E_LFANEW + 4] = b"PE\0\0"
    coff = _E_LFANEW + 4
    struct.pack_into("<I", data, coff + 4, time_date_stamp)   # TimeDateStamp
    opt = coff + 20
    struct.pack_into("<H", data, opt, magic)
    if magic == _PE32_PLUS:
        struct.pack_into("<Q", data, opt + 24, image_base)
    else:
        struct.pack_into("<I", data, opt + 28, image_base)
    struct.pack_into("<III", data, opt + 56, size_of_image, 0x400, checksum)
    return bytes(data)


class FakePeFiles:
    """把假 PE 写进一个临时目录；`cleanup` 时整个删掉。"""

    def __init__(self) -> None:
        self.root = pathlib.Path(tempfile.mkdtemp(prefix="tc-game-profile-"))

    def write(self, name: str, data: bytes) -> pathlib.Path:
        path = self.root / name
        path.write_bytes(data)
        return path

    def cleanup(self) -> None:
        for path in self.root.iterdir():
            path.unlink()
        self.root.rmdir()


class ReadPeHeader(unittest.TestCase):
    def setUp(self) -> None:
        self.files = FakePeFiles()
        self.addCleanup(self.files.cleanup)

    def test_pe32_plus(self):
        path = self.files.write("a.dll", fake_pe(_PE32_PLUS, 0x140000000, 0x62B1000, 0x6AA7A6CD, 0x955C2D))
        header = game_profile.read_pe_header(path)
        self.assertEqual(header.image_base, 0x140000000)
        self.assertEqual(header.size_of_image, 0x62B1000)
        self.assertEqual(header.time_date_stamp, 0x6AA7A6CD)
        self.assertEqual(header.checksum, 0x955C2D)

    def test_pe32(self):
        path = self.files.write("b.dll", fake_pe(_PE32, 0x400000, 0x176000, 0x6A916681, 0x1B8049))
        header = game_profile.read_pe_header(path)
        self.assertEqual(header.image_base, 0x400000)
        self.assertEqual(header.size_of_image, 0x176000)
        self.assertEqual(header.checksum, 0x1B8049)

    def test_not_pe(self):
        path = self.files.write("c.dll", b"not a PE at all" + b"\0" * 64)
        with self.assertRaises(game_profile.ProfileError):
            game_profile.read_pe_header(path)

    def test_missing_file(self):
        with self.assertRaises(game_profile.ProfileError):
            game_profile.read_pe_header(self.files.root / "no-such-file.dll")


class ProfileId(unittest.TestCase):
    def headers(self, **overrides) -> dict:
        base = {
            "Turing Complete.exe": game_profile.PeHeader(0x140000000, 0x62B1000, 0x6AA7A6CD, 0x955C2D),
            "game_engine.dll": game_profile.PeHeader(0x140000000, 0x21B000, 0x6A96B6CE, 0),
            "compile_real.dll": game_profile.PeHeader(0x140000000, 0x176000, 0x6A916681, 0x1B8049),
        }
        base.update(overrides)
        return base

    def test_lines_sorted_by_module_name(self):
        lines = game_profile.identity_lines(self.headers())
        self.assertEqual([line.split("|")[0] for line in lines],
                         ["Turing Complete.exe", "compile_real.dll", "game_engine.dll"])
        self.assertEqual(lines[0], "Turing Complete.exe|062b1000|6aa7a6cd|00955c2d")

    def test_id_ignores_dict_order(self):
        flipped = dict(reversed(list(self.headers().items())))
        self.assertEqual(game_profile.profile_id(self.headers()),
                         game_profile.profile_id(flipped))

    def test_id_distinguishes_module_swap(self):
        """两个模块互换元组是两份构建：只哈希元组（不带模块名）会让它们撞 id。"""
        headers = self.headers()
        swapped = self.headers(**{
            "Turing Complete.exe": headers["game_engine.dll"],
            "game_engine.dll": headers["Turing Complete.exe"],
        })
        self.assertNotEqual(game_profile.profile_id(headers), game_profile.profile_id(swapped))

    def test_id_changes_with_any_tuple_field(self):
        base = game_profile.profile_id(self.headers())
        for replacement in (
            game_profile.PeHeader(0x140000000, 0x62B1000, 0x6AA7A6CD, 0x955C2E),   # checksum
            game_profile.PeHeader(0x140000000, 0x62B1001, 0x6AA7A6CD, 0x955C2D),   # SizeOfImage
            game_profile.PeHeader(0x140000000, 0x62B1000, 0x6AA7A6CE, 0x955C2D),   # TimeDateStamp
        ):
            self.assertNotEqual(base, game_profile.profile_id(
                self.headers(**{"Turing Complete.exe": replacement})))

    def test_id_ignores_image_base(self):
        """`ImageBase` 随链接基址变，与构建内容无关，不进 id。"""
        moved = game_profile.PeHeader(0x180000000, 0x62B1000, 0x6AA7A6CD, 0x955C2D)
        self.assertEqual(game_profile.profile_id(self.headers()),
                         game_profile.profile_id(self.headers(**{"Turing Complete.exe": moved})))


if __name__ == "__main__":
    unittest.main()
