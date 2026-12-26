#!/usr/bin/env python3
"""
Reproducible ARM64 GPU kit fetcher, builder & packager for Sailfish OS 5.2
Droidspaces containers.

Downloads (or verifies cached) pinned upstream ARM64 GPU components with strict
SHA-256 verification, patches Electron ANGLE's libEGL.so SONAME (libEGL.so ->
libAEG.so), validates symlink containment inside stage_root, and packs a clean
root:root / 0755 tarball (no libxml2, no macOS ._* / .DS_Store, no escaping or
dangling symlinks) for extraction to /opt/sfos-gpu inside Sailfish OS 5.2.

Upstream pinned components:
  - ANGLE (libEGL.so, libGLESv2.so): Electron v41.0.0 linux-arm64
  - Mali PanVK-kbase (libvulkan_panfrost.so): JimVulkan/mali-panvk v1.7.0 glibc r11
  - Vulkan Loader 1.4.309 + libXext6 + Vulkan headers: Debian Trixie arm64
  - Minimal X11/XCB/xshmfence/bsd/md client deps: runtime/gpu-kit/deps-arm64/lib
  - Native Sailfish 5.2 ARM64 binaries: compiled from runtime/gpu-kit/src/
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import lzma
import os
import shutil
import struct
import subprocess
import tarfile
import urllib.request
import zipfile
from pathlib import Path

KIT_ROOT = Path(__file__).resolve().parent

ELECTRON_URL = "https://github.com/electron/electron/releases/download/v41.0.0/electron-v41.0.0-linux-arm64.zip"
ELECTRON_SHA256 = "d825d1f482493a66c537e313b5f126c61c3dfb785232d33716c74afdd18833de"
ELECTRON_EGL_RAW_SHA256 = "2ed3c07db739a1a28f00c0b03c9a7b8f7454524209973bea49d344c8f1753b51"
ELECTRON_EGL_PATCHED_SHA256 = "70e5698a99c8156db370e4a791a7f9b6d758dd91cced469e31da49195e47829e"
ELECTRON_GLES_SHA256 = "01cdb7b3b5eb19d1ac96feea73456828be8aedb370227446d04bc640fa6e6181"

PANVK_URL = "https://github.com/JimVulkan/mali-panvk/releases/download/v1.7.0/mali-panvk-glibc-27.0.0-devel-r11.zip"
PANVK_SHA256 = "43870eb5c6ec0ec22627ccb41f77fdce77c1f0ab3d19b0dd2fb87ecf6906ff40"
PANVK_LIB_SHA256 = "b310bde222de2795527321d30383aa7af252069a32de26c3117257270f0e3e70"

DEBIAN_DEBS = {
    "libvulkan1": (
        "https://deb.debian.org/debian/pool/main/v/vulkan-loader/libvulkan1_1.4.309.0-1_arm64.deb",
        "f5f576d8b9e5703702a9f3254c8c5d130bef17da9db4aecd46ba86cec7a08930",
    ),
    "libxext6": (
        "https://deb.debian.org/debian/pool/main/libx/libxext/libxext6_1.3.4-1+b3_arm64.deb",
        "27cf208c6d2924b22ed3b9ceff304b992e1f07ef7b0ef00239585595581dac99",
    ),
    "libvulkan-dev": (
        "https://deb.debian.org/debian/pool/main/v/vulkan-loader/libvulkan-dev_1.4.309.0-1_arm64.deb",
        "3244f0422d3c5cf14f5d13bc48a0cae7786d94ea0ceff22414c094388666e70d",
    ),
}

PINNED_STAGE_SHA256 = {
    "angle/lib/libangle-egl.so": ELECTRON_EGL_PATCHED_SHA256,
    "angle/lib/libangle-gles.so": ELECTRON_GLES_SHA256,
    "icd/libvulkan_panfrost.so": PANVK_LIB_SHA256,
    "deps/lib/libvulkan.so.1.4.309": "22b6ce3145007566e3e47ce1f379135ba9b83e734cba2edc2d0c3e1b28ffeea7",
    "deps/lib/libXext.so.6.4.0": "1c169c283fde27467ad2dc72e7efafe99881c973bb32f8779e02718b6027b651",
}

CURATED_CLIENT_DEPS = [
    ("libX11-xcb.so.1.0.0", "libX11-xcb.so.1"),
    ("libX11.so.6.4.0", "libX11.so.6"),
    ("libXau.so.6.0.0", "libXau.so.6"),
    ("libXdmcp.so.6.0.0", "libXdmcp.so.6"),
    ("libbsd.so.0.12.1", "libbsd.so.0"),
    ("libmd.so.0.1.0", "libmd.so.0"),
    ("libxcb-dri3.so.0.1.0", "libxcb-dri3.so.0"),
    ("libxcb-present.so.0.0.0", "libxcb-present.so.0"),
    ("libxcb-randr.so.0.1.0", "libxcb-randr.so.0"),
    ("libxcb-shm.so.0.0.0", "libxcb-shm.so.0"),
    ("libxcb-sync.so.1.0.0", "libxcb-sync.so.1"),
    ("libxcb-xfixes.so.0.0.0", "libxcb-xfixes.so.0"),
    ("libxcb.so.1.1.0", "libxcb.so.1"),
    ("libxshmfence.so.1.0.0", "libxshmfence.so.1"),
]

FREEDRENO_ICD_JSON = """{
    "file_format_version": "1.0.1",
    "ICD": {
        "library_path": "/opt/turnip/lib/aarch64-linux-gnu/libvulkan_freedreno.so",
        "api_version": "1.4.368",
        "library_arch": "64"
    }
}
"""

PANFROST_ICD_JSON = """{
    "file_format_version": "1.0.1",
    "ICD": {
        "library_path": "/opt/sfos-gpu/icd/libvulkan_panfrost.so",
        "api_version": "1.3.370",
        "library_arch": "64"
    }
}
"""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def file_matches_sha256(path: Path, expected: str) -> bool:
    return path.is_file() and not path.is_symlink() and sha256_bytes(path.read_bytes()) == expected


def patch_soname(data: bytes, old_s: str, new_s: str) -> bytes:
    if len(old_s) != len(new_s):
        raise ValueError(f"SONAME replacement must match length: {old_s!r} vs {new_s!r}")
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum = struct.unpack_from("<HH", data, 58)
    secs = [struct.unpack_from("<IIQQQQI", data, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    buf = bytearray(data)
    old_b = old_s.encode("ascii") + b"\x00"
    new_b = new_s.encode("ascii")
    patched = False
    for _, sh_type, _, _, sh_offset, sh_size, sh_link in secs:
        if sh_type == 6:  # SHT_DYNAMIC
            str_off = secs[sh_link][4]
            for q in range(sh_offset, sh_offset + sh_size, 16):
                tag, val = struct.unpack_from("<qQ", buf, q)
                if tag == 0:
                    break
                if tag == 14:  # DT_SONAME
                    off = str_off + val
                    if bytes(buf[off : off + len(old_b)]) == old_b:
                        buf[off : off + len(new_b)] = new_b
                        patched = True
    if not patched:
        raise RuntimeError(f"SONAME {old_s} not found")
    return bytes(buf)


def fetch_checked(url: str, expected_sha256: str, cache_path: Path) -> bytes:
    if cache_path.is_file() and not cache_path.is_symlink():
        data = cache_path.read_bytes()
        if sha256_bytes(data) == expected_sha256:
            return data
    req = urllib.request.Request(url, headers={"User-Agent": "sfos-gpu-kit/1.0"})
    with urllib.request.urlopen(req, timeout=120) as r:
        data = r.read()
    got = sha256_bytes(data)
    if got != expected_sha256:
        raise RuntimeError(f"SHA-256 mismatch for {url}: got {got}, expected {expected_sha256}")
    cache_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_cache = cache_path.with_suffix(cache_path.suffix + ".tmp")
    tmp_cache.write_bytes(data)
    os.replace(tmp_cache, cache_path)
    return data


def extract_deb_data_tar(deb_bytes: bytes) -> tarfile.TarFile:
    if not deb_bytes.startswith(b"!<arch>\n"):
        raise RuntimeError("Invalid Debian .deb archive magic")
    pos = 8
    while pos + 60 <= len(deb_bytes):
        hdr = deb_bytes[pos : pos + 60]
        name = hdr[:16].decode("ascii", errors="replace").strip().rstrip("/")
        size = int(hdr[48:58].decode("ascii").strip())
        pos += 60
        payload = deb_bytes[pos : pos + size]
        pos += size + (size & 1)
        if name.startswith("data.tar"):
            if name.endswith(".xz"):
                raw = lzma.decompress(payload)
            elif name.endswith(".gz"):
                raw = gzip.decompress(payload)
            elif name == "data.tar":
                raw = payload
            else:
                raise RuntimeError(f"Unsupported .deb data member compression: {name}")
            return tarfile.open(fileobj=io.BytesIO(raw), mode="r:")
    raise RuntimeError("No data.tar.* member found in .deb archive")


def write_symlink(dst: Path, target: str) -> None:
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    dst.symlink_to(target)


def ensure_upstream_staged(
    stage_root: Path,
    cache_dir: Path,
    deps_dir: Path,
    vk_inc_out: Path | None = None,
    force_fetch: bool = False,
) -> None:
    angle_lib = stage_root / "angle/lib"
    deps_lib = stage_root / "deps/lib"
    icd_dir = stage_root / "icd"
    lib_dir = stage_root / "lib"
    bin_dir = stage_root / "bin"
    sysd_dir = stage_root / "systemd"
    for d in (angle_lib, deps_lib, icd_dir, lib_dir, bin_dir, sysd_dir):
        d.mkdir(parents=True, exist_ok=True)

    # 1. Electron v41.0.0 ANGLE (libEGL.so -> SONAME patched to libAEG.so -> libangle-egl.so, libGLESv2.so -> libangle-gles.so)
    egl_dst = angle_lib / "libangle-egl.so"
    gles_dst = angle_lib / "libangle-gles.so"
    if force_fetch or not (
        file_matches_sha256(egl_dst, ELECTRON_EGL_PATCHED_SHA256)
        and file_matches_sha256(gles_dst, ELECTRON_GLES_SHA256)
    ):
        ezip_bytes = fetch_checked(
            ELECTRON_URL, ELECTRON_SHA256, cache_dir / "electron-v41.0.0-linux-arm64.zip"
        )
        with zipfile.ZipFile(io.BytesIO(ezip_bytes)) as zf:
            egl_raw = zf.read("libEGL.so")
            gles_raw = zf.read("libGLESv2.so")
        if sha256_bytes(egl_raw) != ELECTRON_EGL_RAW_SHA256:
            raise RuntimeError("Electron libEGL.so raw SHA-256 mismatch")
        if sha256_bytes(gles_raw) != ELECTRON_GLES_SHA256:
            raise RuntimeError("Electron libGLESv2.so SHA-256 mismatch")
        egl_patched = patch_soname(egl_raw, "libEGL.so", "libAEG.so")
        if sha256_bytes(egl_patched) != ELECTRON_EGL_PATCHED_SHA256:
            raise RuntimeError("Patched libangle-egl.so SHA-256 mismatch")
        egl_dst.write_bytes(egl_patched)
        gles_dst.write_bytes(gles_raw)

    # 2. PanVK-kbase v1.7.0 r11
    panvk_dst = icd_dir / "libvulkan_panfrost.so"
    if force_fetch or not file_matches_sha256(panvk_dst, PANVK_LIB_SHA256):
        pzip_bytes = fetch_checked(
            PANVK_URL, PANVK_SHA256, cache_dir / "mali-panvk-glibc-27.0.0-devel-r11.zip"
        )
        with zipfile.ZipFile(io.BytesIO(pzip_bytes)) as zf:
            panvk_bytes = None
            for zi in zf.infolist():
                if zi.filename.endswith("libvulkan_panfrost.so"):
                    panvk_bytes = zf.read(zi.filename)
                    break
            if panvk_bytes is None:
                raise RuntimeError("libvulkan_panfrost.so missing in PanVK zip")
        if sha256_bytes(panvk_bytes) != PANVK_LIB_SHA256:
            raise RuntimeError("libvulkan_panfrost.so SHA-256 mismatch")
        panvk_dst.write_bytes(panvk_bytes)

    (icd_dir / "freedreno_icd.aarch64.json").write_text(FREEDRENO_ICD_JSON, encoding="utf-8")
    (icd_dir / "panfrost_kbase_icd.aarch64.json").write_text(PANFROST_ICD_JSON, encoding="utf-8")

    # 3. Debian arm64 libvulkan1 (1.4.309), libxext6, and optional libvulkan-dev headers
    vk_dst = deps_lib / "libvulkan.so.1.4.309"
    if force_fetch or not file_matches_sha256(
        vk_dst, PINNED_STAGE_SHA256["deps/lib/libvulkan.so.1.4.309"]
    ):
        url, sha = DEBIAN_DEBS["libvulkan1"]
        deb = fetch_checked(url, sha, cache_dir / "libvulkan1_1.4.309.0-1_arm64.deb")
        with extract_deb_data_tar(deb) as dtf:
            for m in dtf.getmembers():
                if m.isfile() and m.name.endswith("/libvulkan.so.1.4.309"):
                    data = dtf.extractfile(m).read()
                    if sha256_bytes(data) != PINNED_STAGE_SHA256["deps/lib/libvulkan.so.1.4.309"]:
                        raise RuntimeError("Extracted libvulkan.so.1.4.309 SHA-256 mismatch")
                    vk_dst.write_bytes(data)
                    break

    xext_dst = deps_lib / "libXext.so.6.4.0"
    if force_fetch or not file_matches_sha256(
        xext_dst, PINNED_STAGE_SHA256["deps/lib/libXext.so.6.4.0"]
    ):
        url, sha = DEBIAN_DEBS["libxext6"]
        deb = fetch_checked(url, sha, cache_dir / "libxext6_1.3.4-1+b3_arm64.deb")
        with extract_deb_data_tar(deb) as dtf:
            for m in dtf.getmembers():
                if m.isfile() and m.name.endswith("/libXext.so.6.4.0"):
                    data = dtf.extractfile(m).read()
                    if sha256_bytes(data) != PINNED_STAGE_SHA256["deps/lib/libXext.so.6.4.0"]:
                        raise RuntimeError("Extracted libXext.so.6.4.0 SHA-256 mismatch")
                    xext_dst.write_bytes(data)
                    break

    if vk_inc_out is not None and (force_fetch or not (vk_inc_out / "vulkan/vulkan.h").is_file()):
        url, sha = DEBIAN_DEBS["libvulkan-dev"]
        deb = fetch_checked(url, sha, cache_dir / "libvulkan-dev_1.4.309.0-1_arm64.deb")
        vk_inc_out.mkdir(parents=True, exist_ok=True)
        with extract_deb_data_tar(deb) as dtf:
            for m in dtf.getmembers():
                norm = os.path.normpath(m.name).lstrip("./")
                if m.isfile() and (
                    norm.startswith("usr/include/vulkan/") or norm.startswith("usr/include/vk_video/")
                ):
                    rel = norm[len("usr/include/") :]
                    out_p = vk_inc_out / rel
                    out_p.parent.mkdir(parents=True, exist_ok=True)
                    out_p.write_bytes(dtf.extractfile(m).read())

    # 4. Curated X11/XCB/bsd/md client dependencies + canonical relative symlinks
    if deps_dir.is_dir():
        for real_name, soname_link in CURATED_CLIENT_DEPS:
            src_f = deps_dir / real_name
            dst_f = deps_lib / real_name
            if not dst_f.is_file() and src_f.is_file():
                shutil.copy2(src_f, dst_f)
            if dst_f.is_file():
                write_symlink(deps_lib / soname_link, real_name)

    write_symlink(deps_lib / "libXext.so.6", "libXext.so.6.4.0")
    write_symlink(deps_lib / "libvulkan.so.1", "libvulkan.so.1.4.309")
    write_symlink(deps_lib / "libvulkan.so", "libvulkan.so.1")

    write_symlink(angle_lib / "libEGL.so", "libangle-egl-alias.so")
    write_symlink(angle_lib / "libEGL.so.1", "libangle-wayland.so")
    write_symlink(angle_lib / "libGLESv2.so", "libangle-gles.so")
    write_symlink(angle_lib / "libGLESv2.so.2", "libangle-gles-alias.so")
    write_symlink(angle_lib / "libvulkan.so.1", "../../deps/lib/libvulkan.so.1")
    write_symlink(angle_lib / "libvulkan.so", "libvulkan.so.1")

    # 5. Sync systemd units & wrapper from runtime/gpu-kit/systemd
    src_sysd = KIT_ROOT / "systemd"
    if src_sysd.is_dir():
        for name in ("99-sfos-gpu.conf", "sailfish-lipstick.sh", "sfos-gpu-probe.service"):
            sp = src_sysd / name
            if sp.is_file():
                shutil.copy2(sp, sysd_dir / name)


def build_and_install_native_shims(stage_root: Path, src_dir: Path, vk_inc: Path) -> None:
    cmd = [
        "make",
        "-C",
        str(src_dir),
        "clean",
        "all",
        f"VK_INC={vk_inc}",
        f"VK_LIB={stage_root / 'deps/lib'}",
        f"ANGLE_LIB={stage_root / 'angle/lib'}",
    ]
    subprocess.run(cmd, check=True)
    shutil.copy2(src_dir / "libangle-wayland.so", stage_root / "angle/lib/libangle-wayland.so")
    shutil.copy2(src_dir / "libangle-egl-alias.so", stage_root / "angle/lib/libangle-egl-alias.so")
    shutil.copy2(src_dir / "libangle-gles-alias.so", stage_root / "angle/lib/libangle-gles-alias.so")
    shutil.copy2(src_dir / "libsfoskbase.so", stage_root / "lib/libsfoskbase.so")
    shutil.copy2(src_dir / "liblipstick-shm-alpha.so", stage_root / "lib/liblipstick-shm-alpha.so")
    shutil.copy2(src_dir / "sfos-gpucheck", stage_root / "bin/sfos-gpucheck")


def validate_stage_symlinks_and_hashes(stage_root: Path) -> None:
    stage_real = stage_root.resolve()
    for rel_path, expected_sha in PINNED_STAGE_SHA256.items():
        p = stage_root / rel_path
        if not p.is_file() or p.is_symlink():
            raise RuntimeError(f"Missing pinned upstream binary in stage_root: {rel_path}")
        got = sha256_bytes(p.read_bytes())
        if got != expected_sha:
            raise RuntimeError(f"Pinned SHA-256 mismatch for {rel_path}: got {got}, expected {expected_sha}")

    for path in sorted(stage_root.rglob("*")):
        rel = path.relative_to(stage_root).as_posix()
        if path.is_symlink():
            linkname = os.readlink(path)
            if not linkname or os.path.isabs(linkname) or linkname.startswith("/"):
                raise RuntimeError(f"Refusing absolute/empty symlink in tarball: {rel} -> {linkname!r}")
            rel_parent = path.parent.relative_to(stage_root).as_posix()
            base_dir = "" if rel_parent == "." else rel_parent
            norm_target = os.path.normpath(os.path.join(base_dir, linkname)).replace("\\", "/")
            if norm_target in ("", ".", "..") or norm_target.startswith("../") or os.path.isabs(norm_target):
                raise RuntimeError(f"Refusing escaping symlink in tarball: {rel} -> {linkname!r}")
            resolved = path.resolve(strict=True)
            if os.path.commonpath([str(stage_real), str(resolved)]) != str(stage_real):
                raise RuntimeError(f"Symlink resolves outside stage_root: {rel} -> {resolved}")


def pack_clean_tarball(stage_root: Path, out_tar: Path) -> None:
    validate_stage_symlinks_and_hashes(stage_root)
    tmp_tar = out_tar.with_suffix(".gz.tmp")
    count = 0
    with tarfile.open(tmp_tar, "w:gz", compresslevel=6) as tf:
        root_ti = tarfile.TarInfo(name="./")
        root_ti.type = tarfile.DIRTYPE
        root_ti.mode = 0o755
        root_ti.uid = 0
        root_ti.gid = 0
        root_ti.uname = "root"
        root_ti.gname = "root"
        tf.addfile(root_ti)

        for path in sorted(stage_root.rglob("*")):
            rel = path.relative_to(stage_root).as_posix()
            bn = path.name
            if bn.startswith("._") or bn == ".DS_Store" or bn.startswith("libxml2.so"):
                raise RuntimeError(f"Refusing forbidden file in tarball: {rel}")
            arcname = "./" + rel
            ti = tarfile.TarInfo(name=arcname)
            ti.uid = 0
            ti.gid = 0
            ti.uname = "root"
            ti.gname = "root"
            st = os.lstat(path)
            ti.mtime = int(st.st_mtime)
            if path.is_symlink():
                ti.type = tarfile.SYMTYPE
                ti.mode = 0o777
                ti.linkname = os.readlink(path)
                tf.addfile(ti)
            elif path.is_dir():
                ti.type = tarfile.DIRTYPE
                ti.mode = 0o755
                tf.addfile(ti)
            elif path.is_file():
                ti.type = tarfile.REGTYPE
                ti.size = st.st_size
                is_exec = bool(st.st_mode & 0o111) or ".so" in bn or rel.startswith("bin/")
                ti.mode = 0o755 if is_exec else 0o644
                with path.open("rb") as f:
                    tf.addfile(ti, f)
            count += 1
    os.replace(tmp_tar, out_tar)
    print(f"Packed {out_tar} ({count} entries, {out_tar.stat().st_size} bytes)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--stage-dir", type=Path, required=True, help="Staged /opt/sfos-gpu directory")
    ap.add_argument("--out", type=Path, required=True, help="Output .tar.gz path")
    ap.add_argument(
        "--cache-dir",
        type=Path,
        default=KIT_ROOT / ".download-cache",
        help="Download cache directory for SHA-256 verified upstream archives",
    )
    ap.add_argument(
        "--deps-dir",
        type=Path,
        default=KIT_ROOT / "deps-arm64/lib",
        help="Directory containing curated ARM64 X11/XCB/bsd/md client deps",
    )
    ap.add_argument(
        "--fetch",
        action="store_true",
        help="Fetch/verify missing pinned upstream binaries & SONAME-patch ANGLE into --stage-dir",
    )
    ap.add_argument(
        "--force-fetch",
        action="store_true",
        help="Force fresh SHA-256 verified upstream archive extraction & SONAME patching",
    )
    ap.add_argument(
        "--build-native",
        action="store_true",
        help="Compile runtime/gpu-kit/src native ARM64 shims & sfos-gpucheck into --stage-dir",
    )
    ap.add_argument(
        "--vk-inc",
        type=Path,
        default=None,
        help="Vulkan headers include directory (auto-extracted from libvulkan-dev if omitted with --build-native)",
    )
    args = ap.parse_args()

    vk_inc = args.vk_inc
    if args.build_native and vk_inc is None:
        sys_vk = Path("/usr/include/vulkan/vulkan.h")
        vk_inc = Path("/usr/include") if sys_vk.is_file() else (args.cache_dir / "vk-include")

    if args.fetch or args.force_fetch or not (args.stage_dir / "angle/lib/libangle-egl.so").is_file():
        ensure_upstream_staged(
            args.stage_dir,
            args.cache_dir,
            args.deps_dir,
            vk_inc_out=vk_inc if (args.build_native and vk_inc != Path("/usr/include")) else None,
            force_fetch=args.force_fetch,
        )

    if args.build_native:
        assert vk_inc is not None
        build_and_install_native_shims(args.stage_dir, KIT_ROOT / "src", vk_inc)

    pack_clean_tarball(args.stage_dir, args.out)


if __name__ == "__main__":
    main()
