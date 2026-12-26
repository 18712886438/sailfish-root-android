#!/usr/bin/env bash
# Reproducible Sailfish OS 5.2.0.22 ARM64 offline RPM cache builder for CI & local builds.
#
# Populates a fresh $RPM_CACHE directory completely from public Jolla repositories:
#   - https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/
#   - https://releases.jolla.com/jolla-apps/5.2.0.22/aarch64/
# plus the 3 tiny verified third-party RPMs in runtime/third-party-rpms/.
#
# Usage:
#   runtime/ci_fetch_sfos_cache.sh [--rpm-cache <dir>] [--third-party <dir>]
#                                  [--phase all|solve|fetch] [--workers <N>]
#
# Notes:
#   - `--phase all` (default) runs `build_sfos_rootfs.sh solve` (via zypper) and
#     then downloads + SHA-256 verifies all RPMs in parallel via Python 3.
#   - Inside minimal `opensuse/tumbleweed:latest` containers lacking python3,
#     `--phase all` automatically installs `python3-base` via zypper.
#   - On hosts that already have python3 (e.g. GitHub Actions `ubuntu-24.04-arm`),
#     you can run `--phase solve` inside `opensuse/tumbleweed:latest` and
#     `--phase fetch` natively on the host without touching openSUSE mirrors.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RPM_CACHE="${RPM_CACHE:-/rpm-cache}"
THIRD_PARTY_DIR="${THIRD_PARTY_DIR:-$SCRIPT_DIR/third-party-rpms}"
PHASE="all"
WORKERS="${WORKERS:-12}"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --rpm-cache)
            shift
            [ "$#" -gt 0 ] || { echo "ERROR: --rpm-cache requires a directory" >&2; exit 2; }
            RPM_CACHE="$1"
            ;;
        --rpm-cache=*)
            RPM_CACHE="${1#*=}"
            ;;
        --third-party)
            shift
            [ "$#" -gt 0 ] || { echo "ERROR: --third-party requires a directory" >&2; exit 2; }
            THIRD_PARTY_DIR="$1"
            ;;
        --third-party=*)
            THIRD_PARTY_DIR="${1#*=}"
            ;;
        --phase)
            shift
            [ "$#" -gt 0 ] || { echo "ERROR: --phase requires all|solve|fetch" >&2; exit 2; }
            PHASE="$1"
            ;;
        --phase=*)
            PHASE="${1#*=}"
            ;;
        --solve-only)
            PHASE="solve"
            ;;
        --fetch-only)
            PHASE="fetch"
            ;;
        --workers)
            shift
            [ "$#" -gt 0 ] || { echo "ERROR: --workers requires a number" >&2; exit 2; }
            WORKERS="$1"
            ;;
        --workers=*)
            WORKERS="${1#*=}"
            ;;
        -h|--help)
            sed -n '2,23p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "ERROR: Unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

case "$PHASE" in
    all|solve|fetch) ;;
    *) echo "ERROR: Invalid --phase '$PHASE' (expected all|solve|fetch)" >&2; exit 2 ;;
esac

mkdir -p "$RPM_CACHE"

if [ "$PHASE" = "all" ] || [ "$PHASE" = "solve" ]; then
    echo "=== Phase 1/2: Solving Sailfish OS 5.2.0.22 dependency graph via zypper ==="
    SOLVE_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/sfos-solve-root.XXXXXX")"
    trap 'rm -rf "$SOLVE_ROOT"' EXIT
    ROOT="$SOLVE_ROOT" RPM_CACHE="$RPM_CACHE" OUT="$SOLVE_ROOT/out" \
        "$SCRIPT_DIR/build_sfos_rootfs.sh" solve
    rm -rf "$SOLVE_ROOT"
    trap - EXIT

    if [ ! -s "$RPM_CACHE/solve.xml" ] || [ ! -f "$RPM_CACHE/meta/sailfish/repomd.xml" ] || [ ! -f "$RPM_CACHE/meta/sfos-apps/repomd.xml" ]; then
        echo "ERROR: build_sfos_rootfs.sh solve did not produce solve.xml and repodata" >&2
        exit 1
    fi
fi

if [ "$PHASE" = "solve" ]; then
    echo "=== Solve phase complete: $RPM_CACHE/solve.xml ==="
    exit 0
fi

# Ensure Python 3 is available for concurrent SHA-256 verified downloads
if ! command -v python3 >/dev/null 2>&1; then
    if command -v zypper >/dev/null 2>&1; then
        echo "=== Installing python3-base inside openSUSE container ==="
        if [ -d /etc/zypp/repos.d ]; then
            sed -i 's|http://download\.opensuse\.org|https://download.opensuse.org|g' /etc/zypp/repos.d/*.repo 2>/dev/null || true
        fi
        zypper --non-interactive --gpg-auto-import-keys ref -r repo-oss
        zypper --non-interactive in --no-recommends --repo repo-oss python313-base || \
            zypper --non-interactive in --no-recommends --repo repo-oss python3-base
    else
        echo "ERROR: python3 is required for the fetch phase" >&2
        exit 1
    fi
fi

if [ ! -d "$THIRD_PARTY_DIR" ] || [ ! -f "$THIRD_PARTY_DIR/SHA256SUMS" ]; then
    echo "ERROR: Missing third-party RPM staging directory or SHA256SUMS: $THIRD_PARTY_DIR" >&2
    exit 1
fi

echo "=== Phase 2/2: Fetching & SHA-256 verifying Sailfish OS 5.2.0.22 RPMs (workers=$WORKERS) ==="
python3 - "$RPM_CACHE" "$THIRD_PARTY_DIR" "$WORKERS" <<'PY'
from __future__ import annotations

import concurrent.futures
import gzip
import hashlib
import os
import shutil
import sys
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path

rpm_cache = Path(sys.argv[1]).resolve()
third_party_dir = Path(sys.argv[2]).resolve()
workers = max(1, int(sys.argv[3]))

REPO_URLS = {
    "sailfish": "https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/",
    "sfos-apps": "https://releases.jolla.com/jolla-apps/5.2.0.22/aarch64/",
}

HD_GRAPHICS_PKGS = [
    "sailfish-content-graphics-default-z2.0",
    "sailfish-content-graphics-default-z2.5",
    "sailfish-content-graphics-closed-z2.0",
    "sailfish-content-graphics-closed-z2.5",
]

OFFICIAL_STORE_PKGS = [
    "store-client",
    "store-client-common",
    "os-update-service",
    "jolla-settings-system-about-resolution",
]

OFFICIAL_ECOSYSTEM_PKGS = [
    "gobject-introspection",
    "jolla-keyboard-layout-chinese",
    "jolla-settings-accounts-extensions-jolla",
    "jolla-settings-system-developermode",
    "jolla-settings-system-location",
    "jolla-settings-system-orientation",
    "jolla-settings-system-sideloading",
    "pyotherside-qml-plugin-python3-qt5",
    "python3-base",
    "python3-cairo",
    "python3-dbus",
    "python3-gobject",
    "python3-libs",
    "python3-six",
    "python3-sqlite",
    "python3-xdg",
    "qt5-qtimageformats-plugin-webp",
    "ssu-vendor-data-jolla",
]

EXPECTED_THIRD_PARTY = {
    "store/harbour-storeman-0.7.4-release1_sfos4.2.aarch64.rpm": "store",
    "store/sailfishos-chum-gui-0.6.12-1.13.1.bso.aarch64.rpm": "store",
    "ecosystem/harbour-sailfishclub-repo-0.2.24-1.aarch64.rpm": "ecosystem",
}

NS_REPO = {"r": "http://linux.duke.edu/metadata/repo"}
NS_COMMON = {"c": "http://linux.duke.edu/metadata/common"}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def load_repo_primary(repo_name: str) -> tuple[dict[tuple[str, str, str], tuple[str, str]], dict[str, list[tuple[str, str, str, str]]]]:
    meta_dir = rpm_cache / "meta" / repo_name
    repomd_path = meta_dir / "repomd.xml"
    if not repomd_path.is_file():
        raise RuntimeError(f"Missing repomd.xml for repo '{repo_name}': {repomd_path}")

    repomd = ET.parse(repomd_path).getroot()
    primary_href = None
    primary_sha = None
    for data_el in repomd.findall("r:data", NS_REPO):
        if data_el.attrib.get("type") == "primary":
            loc_el = data_el.find("r:location", NS_REPO)
            cs_el = data_el.find("r:checksum", NS_REPO)
            if loc_el is not None:
                primary_href = loc_el.attrib["href"]
            if cs_el is not None and cs_el.attrib.get("type") == "sha256":
                primary_sha = (cs_el.text or "").strip()
            break

    if not primary_href:
        raise RuntimeError(f"No primary metadata entry in {repomd_path}")

    primary_file = meta_dir / Path(primary_href).name
    if not primary_file.is_file():
        raise RuntimeError(f"Missing primary metadata file: {primary_file}")

    if primary_sha:
        got = sha256_file(primary_file)
        if got != primary_sha:
            raise RuntimeError(f"primary.xml.gz SHA-256 mismatch for {repo_name}: got {got}, expected {primary_sha}")

    by_nevra: dict[tuple[str, str, str], tuple[str, str]] = {}
    by_name: dict[str, list[tuple[str, str, str, str]]] = {}

    with gzip.open(primary_file, "rb") as f:
        for _, elem in ET.iterparse(f, events=("end",)):
            if elem.tag == "{http://linux.duke.edu/metadata/common}package":
                name = elem.findtext("c:name", namespaces=NS_COMMON) or ""
                arch = elem.findtext("c:arch", namespaces=NS_COMMON) or ""
                ver_el = elem.find("c:version", namespaces=NS_COMMON)
                loc_el = elem.find("c:location", namespaces=NS_COMMON)
                cs_el = elem.find("c:checksum", namespaces=NS_COMMON)
                if ver_el is not None and loc_el is not None and cs_el is not None:
                    epoch = ver_el.attrib.get("epoch", "0")
                    ver = ver_el.attrib["ver"]
                    rel = ver_el.attrib["rel"]
                    ed_no_ep = f"{ver}-{rel}"
                    ed_ep = f"{epoch}:{ver}-{rel}" if epoch and epoch != "0" else ed_no_ep
                    href = loc_el.attrib["href"]
                    cs_type = cs_el.attrib.get("type", "")
                    cs_val = (cs_el.text or "").strip()
                    if cs_type != "sha256" or len(cs_val) != 64:
                        raise RuntimeError(f"Unexpected checksum type '{cs_type}' for {name} in {repo_name}")
                    by_nevra[(name, ed_ep, arch)] = (href, cs_val)
                    by_nevra[(name, ed_no_ep, arch)] = (href, cs_val)
                    by_name.setdefault(name, []).append((ed_ep, arch, href, cs_val))
                elem.clear()

    print(f"Loaded {repo_name} primary metadata: {len(by_name)} unique packages")
    return by_nevra, by_name


def pick_package_by_name(
    by_name: dict[str, list[tuple[str, str, str, str]]],
    pkg_name: str,
) -> tuple[str, str]:
    cands = by_name.get(pkg_name, [])
    if not cands:
        raise RuntimeError(f"Required package '{pkg_name}' not found in sailfish primary.xml.gz")
    filtered = [c for c in cands if c[1] in ("aarch64", "noarch")]
    if not filtered:
        raise RuntimeError(f"Required package '{pkg_name}' has no aarch64/noarch candidate: {cands}")
    filtered.sort(key=lambda c: c[0])
    _, _, href, sha = filtered[-1]
    return href, sha


def download_verified(url: str, dst: Path, expected_sha256: str, retries: int = 5) -> str:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_file() and not dst.is_symlink():
        if sha256_file(dst) == expected_sha256:
            return "cached"

    tmp_dst = dst.with_name(f".{dst.name}.tmp.{os.getpid()}.{time.monotonic_ns()}")
    last_err: Exception | None = None
    for attempt in range(1, retries + 1):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "sfos-ci-cache-fetcher/1.0"})
            h = hashlib.sha256()
            with urllib.request.urlopen(req, timeout=90) as resp, tmp_dst.open("wb") as out_f:
                while True:
                    buf = resp.read(1 << 16)
                    if not buf:
                        break
                    out_f.write(buf)
                    h.update(buf)
            got = h.hexdigest()
            if got != expected_sha256:
                raise RuntimeError(f"SHA-256 mismatch for {url}: got {got}, expected {expected_sha256}")
            os.replace(tmp_dst, dst)
            return "downloaded"
        except Exception as exc:
            last_err = exc
            try:
                tmp_dst.unlink(missing_ok=True)
            except OSError:
                pass
            if attempt < retries:
                time.sleep(min(2.0 * attempt, 10.0))
    raise RuntimeError(f"Failed downloading {url} after {retries} attempts: {last_err}")


# 1. Load Jolla repository metadata
repo_nevra: dict[str, dict[tuple[str, str, str], tuple[str, str]]] = {}
repo_by_name: dict[str, dict[str, list[tuple[str, str, str, str]]]] = {}
for repo_name in REPO_URLS:
    repo_nevra[repo_name], repo_by_name[repo_name] = load_repo_primary(repo_name)

# 2. Parse solve.xml -> unique (repo, href, sha256) download jobs + destination copies
solve_path = rpm_cache / "solve.xml"
if not solve_path.is_file():
    raise RuntimeError(f"Missing solve.xml: {solve_path}")

solve_tree = ET.parse(solve_path)
solvables = solve_tree.findall(".//to-install/solvable[@type='package']")
if not solvables:
    raise RuntimeError(f"No <solvable type='package'> entries found in {solve_path}")

# Map unique remote artifact (repo, href) -> (sha256, primary_dst, extra_dsts)
jobs: dict[tuple[str, str], tuple[str, Path, list[Path]]] = {}


def register_job(repo_name: str, href: str, sha: str, dst: Path) -> None:
    key = (repo_name, href)
    if key not in jobs:
        jobs[key] = (sha, dst, [])
    else:
        existing_sha, primary_dst, extras = jobs[key]
        if existing_sha != sha:
            raise RuntimeError(f"Conflicting SHA-256 for {repo_name}/{href}")
        if dst != primary_dst and dst not in extras:
            extras.append(dst)


missing_solvables: list[tuple[str, str, str, str]] = []
for s in solvables:
    name = s.attrib["name"]
    edition = s.attrib["edition"]
    arch = s.attrib["arch"]
    repo_name = s.attrib["repository"]
    entry = repo_nevra.get(repo_name, {}).get((name, edition, arch))
    if entry is None:
        missing_solvables.append((repo_name, name, edition, arch))
        continue
    href, sha = entry
    dst = rpm_cache / "packages" / repo_name / href
    register_job(repo_name, href, sha, dst)

if missing_solvables:
    raise RuntimeError(f"{len(missing_solvables)} solve.xml packages missing from primary.xml.gz: {missing_solvables[:10]}")

print(f"Resolved all {len(solvables)} solve.xml packages cleanly (0 missing)")

# 3. Register extra official RPMs (HD graphics, Jolla Store, Ecosystem)
for pkg_name in HD_GRAPHICS_PKGS:
    href, sha = pick_package_by_name(repo_by_name["sailfish"], pkg_name)
    register_job("sailfish", href, sha, rpm_cache / "packages/sailfish" / Path(href).name)

for pkg_name in OFFICIAL_STORE_PKGS:
    href, sha = pick_package_by_name(repo_by_name["sailfish"], pkg_name)
    register_job("sailfish", href, sha, rpm_cache / "packages/store" / Path(href).name)

for pkg_name in OFFICIAL_ECOSYSTEM_PKGS:
    href, sha = pick_package_by_name(repo_by_name["sailfish"], pkg_name)
    register_job("sailfish", href, sha, rpm_cache / "packages/ecosystem" / Path(href).name)

print(f"Scheduled {len(jobs)} unique Jolla RPMs for parallel SHA-256 verified fetch...")

# 4. Parallel download with strict SHA-256 verification
downloaded = 0
cached = 0
t0 = time.monotonic()


def run_one(item: tuple[tuple[str, str], tuple[str, Path, list[Path]]]) -> str:
    (repo_name, href), (sha, primary_dst, extras) = item
    url = REPO_URLS[repo_name] + href
    status = download_verified(url, primary_dst, sha)
    for extra_dst in extras:
        extra_dst.parent.mkdir(parents=True, exist_ok=True)
        if not (extra_dst.is_file() and sha256_file(extra_dst) == sha):
            tmp_copy = extra_dst.with_name(f".{extra_dst.name}.tmp.{os.getpid()}")
            shutil.copy2(primary_dst, tmp_copy)
            os.replace(tmp_copy, extra_dst)
    return status


with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
    futures = [ex.submit(run_one, item) for item in jobs.items()]
    done_count = 0
    total = len(futures)
    for fut in concurrent.futures.as_completed(futures):
        st = fut.result()
        done_count += 1
        if st == "downloaded":
            downloaded += 1
        else:
            cached += 1
        if done_count % 100 == 0 or done_count == total:
            elapsed = time.monotonic() - t0
            print(f"  Progress: {done_count}/{total} RPMs verified ({downloaded} downloaded, {cached} cached, {elapsed:.1f}s)")

# 5. Verify and stage the 3 pinned third-party RPMs from runtime/third-party-rpms/
tp_sums_path = third_party_dir / "SHA256SUMS"
tp_expected: dict[str, str] = {}
for raw_line in tp_sums_path.read_text(encoding="utf-8").splitlines():
    line = raw_line.strip()
    if not line:
        continue
    parts = line.split(None, 1)
    if len(parts) != 2:
        raise RuntimeError(f"Malformed line in {tp_sums_path}: {raw_line!r}")
    sha, rel = parts[0], parts[1].lstrip("*")
    tp_expected[rel] = sha

for rel_path, target_subdir in EXPECTED_THIRD_PARTY.items():
    if rel_path not in tp_expected:
        raise RuntimeError(f"Expected third-party RPM '{rel_path}' missing from {tp_sums_path}")
    src_file = third_party_dir / rel_path
    if not src_file.is_file():
        raise RuntimeError(f"Missing third-party RPM file: {src_file}")
    got_sha = sha256_file(src_file)
    if got_sha != tp_expected[rel_path]:
        raise RuntimeError(f"Third-party RPM SHA-256 mismatch for {rel_path}: got {got_sha}, expected {tp_expected[rel_path]}")
    dst_dir = rpm_cache / "packages" / target_subdir
    dst_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src_file, dst_dir / src_file.name)

print(f"Verified & staged {len(EXPECTED_THIRD_PARTY)} third-party RPMs from {third_party_dir}")

# 6. Write packages/ecosystem/SHA256SUMS covering all 19 ecosystem RPMs
eco_dir = rpm_cache / "packages/ecosystem"
eco_rpms = sorted(p for p in eco_dir.glob("*.rpm") if p.is_file())
if len(eco_rpms) != len(OFFICIAL_ECOSYSTEM_PKGS) + 1:
    raise RuntimeError(f"Expected {len(OFFICIAL_ECOSYSTEM_PKGS) + 1} ecosystem RPMs, found {len(eco_rpms)}")

sums_lines = [f"{sha256_file(p)}  {p.name}\n" for p in eco_rpms]
(eco_dir / "SHA256SUMS").write_text("".join(sums_lines), encoding="utf-8")

# 7. Final inventory verification
hd_rpms = sorted((rpm_cache / "packages/sailfish").glob("sailfish-content-graphics-*-z2.*.rpm"))
store_rpms = sorted((rpm_cache / "packages/store").glob("*.rpm"))
assert len(hd_rpms) == len(HD_GRAPHICS_PKGS), f"HD graphics RPM count mismatch: {len(hd_rpms)}"
assert len(store_rpms) == len(OFFICIAL_STORE_PKGS) + 2, f"Store RPM count mismatch: {len(store_rpms)}"

print(
    f"SFOS_CACHE_OK: solve={len(solvables)} hd={len(hd_rpms)} "
    f"store={len(store_rpms)} ecosystem={len(eco_rpms)} (SHA256SUMS written)"
)
PY
