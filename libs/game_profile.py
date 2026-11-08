#!python3
"""游戏构建画像：三个模块的 PE 元组 → `profile_id`（设计 §9 的唯一来源）。

另外两个读数不能当画像，别混用：

    game_build_id()     Steam 的 buildid —— 旁证；手拷游戏目录读不到
    game_fingerprint()  `compile.dll` 的内容指纹 —— 转发层换过它就变，与构建无关

`profile_id` 的算法固定成：按**模块名排序**后逐条拼
`模块名|SizeOfImage|TimeDateStamp|CheckSum`（后三段 8 位小写十六进制、`|` 分隔、
条目间 `\\n`），整串取 sha256 的十六进制。模块名必须进哈希 —— 只哈希三个元组的话，
两个模块互换元组会撞成同一个 id，而那是两份不同的构建；排序必须固定 —— 否则字典
顺序（或遍历顺序）一变就换 id，画像文件对不上。

RVA 不在这一层：这条只回答「这是哪次构建」。目标函数地址由 `tools/agent_profile.py`
从当前 PE 现取。
"""
from __future__ import annotations

import hashlib
import pathlib
import struct
from dataclasses import dataclass

# 画像的三个模块（顺序即报错时的排列顺序，不参与 id 计算）
PROFILE_MODULES = ("Turing Complete.exe", "game_engine.dll", "compile_real.dll")

_PE32_MAGIC = 0x10B
_PE32_PLUS_MAGIC = 0x20B


class ProfileError(RuntimeError):
    """画像取不到（文件缺失 / 不是 PE / 头读不全）—— 不是「画像不匹配」。"""


@dataclass(frozen=True)
class PeHeader:
    """画像用到的四个头字段。`image_base` 只用于把 VA 换回 RVA，不进 id。"""

    image_base: int
    size_of_image: int
    time_date_stamp: int
    checksum: int


def read_pe_header(path: pathlib.Path) -> PeHeader:
    """PE 头里的 `SizeOfImage` / `TimeDateStamp` / `CheckSum` / `ImageBase`。

    `SizeOfImage` 与 `CheckSum` 在 PE32 与 PE32+ 的 optional 头里**同偏移**（56 / 64），
    只有 `ImageBase` 分叉（28 是 4 字节、24 是 8 字节）。所以 magic 只需用来定位
    ImageBase；判错 magic 会让 RVA 全错一个常量，比读不出来更难查。
    """
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise ProfileError(f"读不了 {path}：{exc}") from exc

    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ProfileError(f"{path} 不是 PE（缺 MZ 头）")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if e_lfanew + 24 > len(data) or data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        raise ProfileError(f"{path}: e_lfanew(0x{e_lfanew:x}) 处不是 PE 签名")

    coff = e_lfanew + 4
    (time_date_stamp,) = struct.unpack_from("<I", data, coff + 4)
    opt = coff + 20
    if opt + 68 > len(data):
        raise ProfileError(f"{path}: optional 头在 0x{opt:x} 处被文件截断")
    (magic,) = struct.unpack_from("<H", data, opt)
    if magic == _PE32_PLUS_MAGIC:
        (image_base,) = struct.unpack_from("<Q", data, opt + 24)
    elif magic == _PE32_MAGIC:
        (image_base,) = struct.unpack_from("<I", data, opt + 28)
    else:
        raise ProfileError(f"{path}: 不认识的 optional 头 magic 0x{magic:x}")

    size_of_image, _size_of_headers, checksum = struct.unpack_from("<III", data, opt + 56)
    return PeHeader(image_base, size_of_image, time_date_stamp, checksum)


def _missing_hint(name: str) -> str:
    if name == "compile_real.dll":
        return ("转发层没部署时它就是原版 compile.dll 的一份副本："
                "cp compile.dll compile_real.dll（别为了这个去部署转发层）")
    return "TC_GAME_DIR 指错了，或游戏没装全"


def read_profile_modules(game_dir: pathlib.Path) -> dict[str, PeHeader]:
    """三个模块的头字段，键是文件名。缺任何一个都抛错，不静默少算一个。

    `compile_real.dll` 特意不回落成 `compile.dll`：部署过转发层时 `compile.dll`
    是我们那份（内容与哈希都会变），回落会让 id 随部署状态漂移，而 `compile_real.dll`
    才是进程里真正跑着的那份原版。
    """
    headers: dict[str, PeHeader] = {}
    for name in PROFILE_MODULES:
        path = game_dir / name
        if not path.is_file():
            raise ProfileError(f"找不到 {path} —— {_missing_hint(name)}")
        headers[name] = read_pe_header(path)
    return headers


def identity_lines(headers: dict[str, PeHeader]) -> list[str]:
    """id 的规范形式：按模块名排序的 `模块名|SizeOfImage|TimeDateStamp|CheckSum`。"""
    return [
        f"{name}|{header.size_of_image:08x}|{header.time_date_stamp:08x}|{header.checksum:08x}"
        for name, header in sorted(headers.items())
    ]


def profile_id(headers: dict[str, PeHeader]) -> str:
    """`game_profile_id`：`identity_lines()` 的行用 `\\n` 连起来取 sha256。"""
    blob = "\n".join(identity_lines(headers))
    return hashlib.sha256(blob.encode("utf-8")).hexdigest()
