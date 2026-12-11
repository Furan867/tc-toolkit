#!python3
"""下载或离线导入 Windows LLVM 的 C API 头文件与 DLL。"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tarfile
import tempfile
import zipfile

API = "https://api.github.com/repos/llvm/llvm-project/releases/"
ASSET_SUFFIX = "x86_64-pc-windows-msvc.tar.zst"
DEPS = Path(__file__).resolve().parents[1] / ".deps"
HEADER = "include/llvm-c/Core.h"
RUNTIME = "bin/LLVM-C.dll"


def release_asset(tag: str) -> tuple[str, dict]:
    ref = "latest" if tag == "latest" else f"tags/{tag}"
    result = subprocess.run(
        ["curl", "-fsSL", "--retry", "3", "-H", "User-Agent: tc-fetch_llvm", API + ref],
        check=True, capture_output=True,
    )
    release = json.loads(result.stdout)
    for asset in release.get("assets", []):
        if asset["name"].endswith(ASSET_SUFFIX):
            return release["tag_name"], asset
    raise ValueError(f"发行版 {tag} 没有 {ASSET_SUFFIX} 包。")


def cached_archive(dest: Path, tag: str | None) -> Path:
    if tag and tag != "latest":
        return dest / f"clang+llvm-{tag.removeprefix('llvmorg-')}-{ASSET_SUFFIX}"
    choices = sorted(p for p in dest.glob(f"clang+llvm-*-{ASSET_SUFFIX}") if p.is_file())
    if len(choices) != 1:
        listed = "、".join(p.name for p in choices) or "无"
        raise ValueError(f"{dest} 中无法唯一选出 LLVM 包（{listed}）；请用 --archive 指定文件。")
    return choices[0]


def recorded_digest(archive: Path, root: Path) -> str:
    try:
        old = json.loads((root / "llvm.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return ""
    return (old.get("sha256") or "") if old.get("asset") == archive.name else ""


def download(url: str, dest: Path) -> None:
    if not url.startswith("https://"):
        raise ValueError(f"拒绝非 HTTPS 下载：{url}")
    dest.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        ["curl", "-fL", "--retry", "10", "--retry-all-errors", "--retry-delay", "3",
         "--speed-limit", "4096", "--speed-time", "60", "-C", "-", "-o", str(dest), url],
        check=True,
    )


def sha256(path: Path) -> str:
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def zstd_decoder():
    try:
        from compression import zstd
    except ImportError:
        try:
            import zstandard
        except ImportError:
            raise ValueError(
                "解 .tar.zst 请用 Python 3.14，或为当前 Python 安装 Python 解码模块：\n"
                "  python -m pip install zstandard\n"
                "也可导入 ZIP，或让 TC_LLVM_DIR 指向已解压的 LLVM。"
            ) from None
        return False, zstandard
    return True, zstd


@contextmanager
def tar_stream(archive: Path):
    with archive.open("rb") as source:
        if archive.suffix.lower() != ".zst":
            yield source
            return
        builtin, zstd = zstd_decoder()
        # The official archive can declare a 1 GiB window, which the default
        # decoder settings (including Windows tar.exe) need not accept.
        try:
            if builtin:
                options = {zstd.DecompressionParameter.window_log_max: 30}
                with zstd.ZstdFile(source, "rb", options=options) as stream:
                    yield stream
            else:
                decoder = zstd.ZstdDecompressor(max_window_size=1 << 30)
                with decoder.stream_reader(source, read_across_frames=True) as stream:
                    yield stream
        except zstd.ZstdError as exc:
            raise ValueError(f"Zstandard 解压失败：{exc}") from exc


def member_path(name: str, extras: set[str]) -> tuple[str, str] | None:
    path = PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts or "\\" in name or ":" in name:
        return None
    for count in range(min(2, len(path.parts))):
        rel = "/".join(path.parts[count:])
        if (rel in extras or rel in (RUNTIME, "LLVM-C.dll", "lib/LLVM-C.lib")
                or rel.startswith("include/")):
            return "/".join(path.parts[:count]), rel
    return None


def extract(archive: Path, root: Path, extras: set[str]) -> list[str]:
    got: set[str] = set()
    package_prefix = None
    root.parent.mkdir(parents=True, exist_ok=True)
    # A corrupt or incomplete download must not overwrite a working LLVM.
    with tempfile.TemporaryDirectory(prefix="llvm-import-", dir=root.parent) as temp:
        stage = Path(temp)

        def store(name, open_member):
            nonlocal package_prefix
            selected = member_path(name, extras)
            if selected is None:
                return
            prefix, rel = selected
            if (package_prefix is not None and prefix != package_prefix) or rel in got:
                raise ValueError(f"包内有多个 LLVM 布局或重复成员：{name}")
            package_prefix = prefix
            dst = stage / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            with open_member() as source, dst.open("wb") as output:
                shutil.copyfileobj(source, output)
            got.add(rel)

        if archive.suffix.lower() == ".zip":
            with zipfile.ZipFile(archive) as bundle:
                for member in bundle.infolist():
                    if not member.is_dir():
                        store(member.filename, lambda: bundle.open(member))
        else:
            with tar_stream(archive) as stream:
                with tarfile.open(fileobj=stream, mode="r|*") as bundle:
                    for member in bundle:
                        if member.isfile():
                            store(member.name, lambda: bundle.extractfile(member))
                while stream.read(1 << 20):
                    pass
        missing = (extras | {HEADER}) - got
        if not got.intersection((RUNTIME, "LLVM-C.dll")):
            missing.add(RUNTIME)
        if missing:
            raise ValueError(f"压缩包缺少：{'、'.join(sorted(missing))}")
        if "LLVM-C.dll" in got:
            if RUNTIME in got:
                raise ValueError("包里有两份 LLVM-C.dll，无法确定该用哪一份。")
            (stage / "bin").mkdir(exist_ok=True)
            (stage / "LLVM-C.dll").replace(stage / RUNTIME)
            got.remove("LLVM-C.dll")
            got.add(RUNTIME)
        for rel in sorted(got):
            dst = root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            (stage / rel).replace(dst)
    return sorted(got)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", help="下载指定 LLVM 版本（默认 GitHub 最新发布）")
    parser.add_argument("--archive", type=Path, help="直接导入本地 ZIP 或 tar 包，不联网")
    parser.add_argument("--dest", type=Path, default=DEPS / "downloads", help="下载缓存目录")
    parser.add_argument("--root", type=Path, default=DEPS / "llvm", help="目标 LLVM 目录")
    parser.add_argument("--offline", action="store_true", help="仅用缓存；只有一份包时不用传 --tag")
    parser.add_argument("--list", action="store_true", help="只列所选包，不下载或解包")
    parser.add_argument("--extra", action="append", default=[], help="附带解出的包内路径，可重复")
    parser.add_argument("--no-keep", action="store_true", help="解包成功后删除下载缓存")
    args = parser.parse_args()
    if args.archive and args.tag:
        parser.error("--archive 不需要也不能同时指定 --tag")
    if args.archive and args.no_keep:
        parser.error("--no-keep 不删除手动指定的包")
    try:
        tag = args.tag
        if args.archive or args.offline:
            archive = args.archive or cached_archive(args.dest, tag)
            size = archive.stat().st_size
            digest = recorded_digest(archive, args.root)
            match = re.match(r"clang\+llvm-(\d+\.\d+(?:\.\d+)?)-", archive.name)
            tag = f"llvmorg-{match[1]}" if match else None
            url = None
        else:
            tag, asset = release_asset(tag or "latest")
            archive = args.dest / asset["name"]
            size = asset["size"]
            digest = (asset.get("digest") or "").removeprefix("sha256:")
            url = asset["browser_download_url"]
        print(f"LLVM 包：{archive} ({size / 1048576:.1f} MiB)，版本：{tag or '本地包'}")
        if args.list:
            print(f"预期 SHA-256：{digest or '未提供'}")
            return 0
        if archive.suffix.lower() == ".zst":
            zstd_decoder()
        if url and (not archive.is_file() or archive.stat().st_size != size):
            download(url, archive)
        if archive.stat().st_size != size:
            raise ValueError(f"压缩包大小不符：{archive}")
        actual = sha256(archive)
        if digest and actual != digest:
            raise ValueError(f"压缩包 SHA-256 不符：{archive}\n预期 {digest}\n实际 {actual}")
        files = extract(archive, args.root, set(args.extra))
        meta = {"tag": tag, "asset": archive.name, "size": size, "sha256": actual,
                "files": files, "file_sha256": {name: sha256(args.root / name) for name in files}}
        (args.root / "llvm.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
        print(f"已导入 {len(files)} 个文件到 {args.root}；包 SHA-256：{actual}")
        if args.no_keep:
            archive.unlink()
    except (OSError, ValueError, tarfile.TarError, zipfile.BadZipFile,
            subprocess.CalledProcessError) as exc:
        parser.exit(1, f"LLVM 导入失败：{exc}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
