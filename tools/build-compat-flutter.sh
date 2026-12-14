#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Self-contained Flutter v1 Sidecar (`compat-flutter-v1`) dependency fetcher & runtime packager
# for 64-bit OpenFalcon targets (aarch64 Bookworm glibc 2.36 closure + x86_64 host simulator).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OF_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

ENGINE_REV="af7e796e16"
ENG_FULL_REV="af7e796e161ae0bb1ff0758c71a7105418bd9ded"
FRAMEWORK_REV="6a19cca564"
FLUTTER_VER="3.47.5"
VM_SNAPSHOT_HASH="0451907c2eaa8467e848c0067bfe8ed4"
DENIAL_BASE_URL="https://github.com/denialwm/denial/releases/download/v0.7.0"
FLUTTER_INFRA_BASE="${FLUTTER_STORAGE_BASE_URL:-https://storage.flutter-io.cn}/flutter_infra_release/flutter/${ENG_FULL_REV}"

MODE="${1:-all}"
shift || true
ARCH="aarch64"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch)
            ARCH="${2:-aarch64}"
            shift 2
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if [[ -n "${OF_SDK_BUILD_ROOT:-}" ]]; then
    SDK_ROOT="${OF_SDK_BUILD_ROOT}"
elif [[ -d "${OF_DIR}/../build" ]]; then
    SDK_ROOT="$(cd "${OF_DIR}/.." && pwd)/build"
else
    SDK_ROOT="${OF_DIR}/build/sdk"
fi

DL_DIR="${OF_DL_DIR:-${SDK_ROOT}/.dl}"
ENG_CACHE="${DL_DIR}/flutter-${FLUTTER_VER}-${ENGINE_REV}"
BOOKWORM_SYSROOT="${BOOKWORM_SYSROOT:-${SDK_ROOT}/bookworm-sysroot}"

dl_file() {
    local url="$1"
    local dst="$2"
    mkdir -p "$(dirname "${dst}")"
    if [[ ! -s "${dst}" ]]; then
        echo "[compat-flutter-v1] Downloading $(basename "${dst}")..."
        curl -fsSL --retry 3 -o "${dst}.tmp" "${url}"
        mv -f "${dst}.tmp" "${dst}"
    fi
}

ensure_deps() {
    mkdir -p "${ENG_CACHE}"
    if [[ "${ARCH}" == "aarch64" ]]; then
        dl_file "${DENIAL_BASE_URL}/denial-flutter-engine_0.7.0-1_arm64.deb" "${ENG_CACHE}/denial-flutter-engine_0.7.0-1_arm64.deb"
        dl_file "${FLUTTER_INFRA_BASE}/linux-arm64-release/linux-arm64-flutter-gtk.zip" "${ENG_CACHE}/linux-arm64-flutter-gtk.zip"
        if [[ ! -f "${BOOKWORM_SYSROOT}/lib/aarch64-linux-gnu/libc.so.6" || \
              ! -f "${BOOKWORM_SYSROOT}/usr/lib/aarch64-linux-gnu/libfontconfig.so.1" ]]; then
            if [[ -x "${OF_DIR}/../scripts/setup-bookworm-sysroot.sh" ]]; then
                "${OF_DIR}/../scripts/setup-bookworm-sysroot.sh"
            else
                echo "[compat-flutter-v1] ERROR: Missing Debian Bookworm arm64 sysroot at ${BOOKWORM_SYSROOT}." >&2
                exit 1
            fi
        fi
    elif [[ "${ARCH}" == "x86_64" ]]; then
        dl_file "${DENIAL_BASE_URL}/denial-flutter-engine_0.7.0-1_amd64.deb" "${ENG_CACHE}/denial-flutter-engine_0.7.0-1_amd64.deb"
    else
        echo "[compat-flutter-v1] Unsupported arch '${ARCH}' (expected aarch64 or x86_64)" >&2
        exit 1
    fi
    echo "[compat-flutter-v1] Engine artifacts cached at ${ENG_CACHE}"
}

verify_pack_closure() {
    local pack_dir="$1"
    local readelf_bin="$2"
    local arch="$3"
    python3 - "${pack_dir}" "${readelf_bin}" "${arch}" <<'PYEOF'
import os
import subprocess
import sys

pack_dir, readelf_bin, arch = sys.argv[1:4]
lib_dir = os.path.join(pack_dir, "lib")
bin_path = os.path.join(pack_dir, "bin", "flutter_subengine")

if not os.path.isfile(bin_path):
    raise RuntimeError(f"Missing {bin_path}")

avail = set(os.listdir(lib_dir))
targets = [bin_path]
for name in sorted(avail):
    fp = os.path.join(lib_dir, name)
    if os.path.islink(fp):
        target = os.readlink(fp)
        if os.path.isabs(target) or ".." in target.split("/"):
            raise RuntimeError(f"Non-local symlink in flutter pack: {name} -> {target}")
        if not os.path.exists(fp):
            raise RuntimeError(f"Broken symlink in flutter pack: {name} -> {target}")
        continue
    if os.path.isfile(fp):
        with open(fp, "rb") as rf:
            if rf.read(4) == b"\x7fELF":
                targets.append(fp)

# On host x86_64, system glibc/fontconfig are used natively rather than bundled.
host_system_allowed = {
    "linux-vdso.so.1", "ld-linux-x86-64.so.2", "libc.so.6", "libm.so.6",
    "libdl.so.2", "libpthread.so.0", "librt.so.1", "libstdc++.so.6",
    "libgcc_s.so.1", "libfontconfig.so.1",
}

missing = []
for fp in targets:
    out = subprocess.check_output([readelf_bin, "-d", fp], text=True)
    for line in out.splitlines():
        if "(NEEDED)" in line and "[" in line and "]" in line:
            dep = line.split("[", 1)[1].split("]", 1)[0]
            if dep in avail:
                continue
            if arch == "x86_64" and dep in host_system_allowed:
                continue
            missing.append((os.path.relpath(fp, pack_dir), dep))

if missing:
    raise RuntimeError(f"Unresolved DT_NEEDED in compat-flutter-v1 pack ({arch}): {missing}")

print(f"[compat-flutter-v1] Verified ELF DT_NEEDED closure across {len(targets)} binaries ({len(avail)} lib entries, arch={arch}).")
PYEOF
}

package_pack() {
    ensure_deps

    local build_dir pack_dir strip_bin readelf_bin eng_deb
    if [[ "${ARCH}" == "aarch64" ]]; then
        build_dir="${FLUTTER_V1_BUILD_DIR:-${OF_DIR}/build/compat-flutter-v1}"
        pack_dir="${FLUTTER_V1_PACK_DIR:-${OF_DIR}/build/compat-flutter-v1-pack}"
        eng_deb="${ENG_CACHE}/denial-flutter-engine_0.7.0-1_arm64.deb"
        strip_bin="aarch64-linux-gnu-strip"
        readelf_bin="aarch64-linux-gnu-readelf"
    else
        build_dir="${FLUTTER_V1_BUILD_DIR:-${OF_DIR}/build/host-flutter-v1}"
        pack_dir="${FLUTTER_V1_PACK_DIR:-${OF_DIR}/build/host-flutter-v1-pack}"
        eng_deb="${ENG_CACHE}/denial-flutter-engine_0.7.0-1_amd64.deb"
        strip_bin="strip"
        readelf_bin="readelf"
    fi

    if [[ ! -f "${build_dir}/flutter_subengine" ]]; then
        echo "[compat-flutter-v1] ERROR: Missing ${build_dir}/flutter_subengine" >&2
        exit 1
    fi

    local stage_dir="${pack_dir}.staging"
    local deb_tmp
    deb_tmp="$(mktemp -d)"
    rm -rf "${stage_dir}"
    mkdir -p "${stage_dir}/bin" "${stage_dir}/lib" "${stage_dir}/share/licenses"

    cp -f "${build_dir}/flutter_subengine" "${stage_dir}/bin/flutter_subengine"
    chmod 0755 "${stage_dir}/bin/flutter_subengine"

    (
        cd "${deb_tmp}"
        ar x "${eng_deb}"
        tar -xf data.tar.*
    )
    cp -f "${deb_tmp}/usr/lib/denial/flutter/data/icudtl.dat" "${stage_dir}/share/icudtl.dat"
    cp -f "${deb_tmp}/usr/lib/denial/flutter/lib/libflutter_engine.so" "${stage_dir}/lib/libflutter_engine.so"
    chmod 0755 "${stage_dir}/lib/libflutter_engine.so"
    for lic in LICENSE.flutter LICENSE.third_party; do
        if [[ -f "${deb_tmp}/usr/share/licenses/denial-flutter-engine/${lic}" ]]; then
            cp -f "${deb_tmp}/usr/share/licenses/denial-flutter-engine/${lic}" "${stage_dir}/share/licenses/${lic}"
        fi
    done
    rm -rf "${deb_tmp}"

    for ca_cand in /etc/ssl/certs/ca-certificates.crt /etc/ca-certificates/extracted/tls-ca-bundle.pem; do
        if [[ -s "${ca_cand}" ]]; then
            cp -f "${ca_cand}" "${stage_dir}/share/ca-certificates.crt"
            break
        fi
    done

    if ! python3 -c 'import sys; sys.exit(0 if sys.argv[1].encode() in open(sys.argv[2], "rb").read() else 1)' "${VM_SNAPSHOT_HASH}" "${stage_dir}/lib/libflutter_engine.so"; then
        echo "[compat-flutter-v1] ERROR: libflutter_engine.so missing expected Dart VM hash ${VM_SNAPSHOT_HASH}" >&2
        exit 1
    fi

    if command -v "${strip_bin}" >/dev/null 2>&1; then
        "${strip_bin}" --strip-unneeded "${stage_dir}/bin/flutter_subengine" || true
        "${strip_bin}" --strip-unneeded "${stage_dir}/lib/libflutter_engine.so" || true
    fi

    if [[ "${ARCH}" == "aarch64" ]]; then
        # Optionally build aarch64 libsqlite3.so.0 (FTS5 enabled) if sqlite3 tarball is cached
        if [[ -f "${DL_DIR}/sqlite3_3.40.1.orig.tar.xz" ]]; then
            local sq_build="${SDK_ROOT}/.compat-flutter-sqlite"
            if [[ ! -f "${sq_build}/libsqlite3.so.0.8.6" ]]; then
                echo "[compat-flutter-v1] Building aarch64 libsqlite3.so.0.8.6 (FTS5)..."
                rm -rf "${sq_build}"
                mkdir -p "${sq_build}/src"
                tar -xf "${DL_DIR}/sqlite3_3.40.1.orig.tar.xz" -C "${sq_build}/src"
                local sq_src
                sq_src="$(find "${sq_build}/src" -maxdepth 1 -type d -name 'sqlite*' | head -n 1)"
                if [[ ! -f "${sq_src}/sqlite3.c" ]]; then
                    mkdir -p "${sq_build}/gen"
                    (cd "${sq_build}/gen" && "${sq_src}/configure" --disable-tcl >/dev/null && make -j"$(nproc)" sqlite3.c sqlite3.h >/dev/null)
                    cp -f "${sq_build}/gen/sqlite3.c" "${sq_build}/gen/sqlite3.h" "${sq_src}/"
                fi
                aarch64-linux-gnu-gcc --sysroot="${BOOKWORM_SYSROOT}" \
                    -B"${BOOKWORM_SYSROOT}/usr/lib/aarch64-linux-gnu" \
                    -L"${BOOKWORM_SYSROOT}/usr/lib/aarch64-linux-gnu" \
                    -L"${BOOKWORM_SYSROOT}/lib/aarch64-linux-gnu" \
                    -Wl,-rpath-link,"${BOOKWORM_SYSROOT}/usr/lib/aarch64-linux-gnu:${BOOKWORM_SYSROOT}/lib/aarch64-linux-gnu" \
                    -O2 -fPIC -shared \
                    -Wl,-soname,libsqlite3.so.0 -Wl,-rpath,'$ORIGIN' \
                    -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS4 -DSQLITE_ENABLE_FTS5 \
                    -DSQLITE_ENABLE_JSON1 -DSQLITE_ENABLE_RTREE -DSQLITE_DEFAULT_MEMSTATUS=0 \
                    "${sq_src}/sqlite3.c" -o "${sq_build}/libsqlite3.so.0.8.6" -lpthread -ldl -lm
                "${strip_bin}" --strip-unneeded "${sq_build}/libsqlite3.so.0.8.6" || true
            fi
            cp -f "${sq_build}/libsqlite3.so.0.8.6" "${stage_dir}/lib/libsqlite3.so.0.8.6"
            chmod 0755 "${stage_dir}/lib/libsqlite3.so.0.8.6"
            ln -sfn libsqlite3.so.0.8.6 "${stage_dir}/lib/libsqlite3.so.0"
            ln -sfn libsqlite3.so.0 "${stage_dir}/lib/libsqlite3.so"
        fi

        # Recursively collect complete DT_NEEDED ELF closure from Debian Bookworm arm64 sysroot
        python3 - "${stage_dir}" "${BOOKWORM_SYSROOT}" "${readelf_bin}" <<'PYEOF'
import os, shutil, subprocess, sys

stage_dir, sysroot, readelf_bin = sys.argv[1:4]
lib_dst = os.path.join(stage_dir, "lib")
search_dirs = [
    os.path.join(sysroot, "lib/aarch64-linux-gnu"),
    os.path.join(sysroot, "usr/lib/aarch64-linux-gnu"),
]

def find_lib(soname):
    for d in search_dirs:
        cand = os.path.join(d, soname)
        if os.path.exists(cand):
            return cand
    return None

def copy_soname(soname):
    dst = os.path.join(lib_dst, soname)
    if os.path.lexists(dst):
        return []
    src = find_lib(soname)
    if not src:
        raise RuntimeError(f"Missing sysroot library {soname} in {search_dirs}")
    real = os.path.realpath(src)
    real_base = os.path.basename(real)
    real_dst = os.path.join(lib_dst, real_base)
    if not os.path.exists(real_dst):
        shutil.copy2(real, real_dst)
        os.chmod(real_dst, 0o755)
    if soname != real_base and not os.path.lexists(dst):
        os.symlink(real_base, dst)
    out = subprocess.check_output([readelf_bin, "-d", real_dst], text=True)
    needed = []
    for line in out.splitlines():
        if "(NEEDED)" in line and "[" in line and "]" in line:
            needed.append(line.split("[", 1)[1].split("]", 1)[0])
    return needed

queue = [
    "ld-linux-aarch64.so.1",
    "librt.so.1",
    "libresolv.so.2",
    "libutil.so.1",
    "libanl.so.1",
]
for opt_soname in ("libatomic.so.1",):
    if find_lib(opt_soname):
        queue.append(opt_soname)
for seed in (os.path.join(stage_dir, "bin/flutter_subengine"),
             os.path.join(stage_dir, "lib/libflutter_engine.so")):
    out = subprocess.check_output([readelf_bin, "-d", seed], text=True)
    for line in out.splitlines():
        if "(NEEDED)" in line and "[" in line and "]" in line:
            queue.append(line.split("[", 1)[1].split("]", 1)[0])

seen = set()
while queue:
    soname = queue.pop(0)
    if soname in seen:
        continue
    seen.add(soname)
    if os.path.lexists(os.path.join(lib_dst, soname)):
        continue
    for dep in copy_soname(soname):
        if dep not in seen:
            queue.append(dep)
PYEOF
    fi

    cat > "${stage_dir}/engine-abi.json" <<EOF
{
  "abi": "flutter-v1",
  "arch": "${ARCH}",
  "flutterVersion": "${FLUTTER_VER}",
  "engineRevision": "${ENGINE_REV}",
  "frameworkRevision": "${FRAMEWORK_REV}"
}
EOF
    cat > "${stage_dir}/addon_meta.json" <<EOF
{
  "addon_id": "compat-flutter-v1",
  "arch": "${ARCH}",
  "target_abi": "${ARCH}-flutter-v1",
  "engineRevision": "${ENGINE_REV}",
  "flutterVersion": "${FLUTTER_VER}"
}
EOF

    verify_pack_closure "${stage_dir}" "${readelf_bin}" "${ARCH}"

    rm -rf "${pack_dir}"
    mv "${stage_dir}" "${pack_dir}"
    echo "[compat-flutter-v1] Packaged self-contained runtime at ${pack_dir}:"
    du -sh "${pack_dir}"
}

case "${MODE}" in
    deps)
        ensure_deps
        ;;
    package)
        package_pack
        ;;
    all)
        ensure_deps
        if [[ "${ARCH}" == "aarch64" ]]; then
            make -C "${OF_DIR}" compat-flutter-v1
        else
            make -C "${OF_DIR}" host-flutter-v1-pack
            exit 0
        fi
        package_pack
        ;;
    *)
        echo "Usage: $0 {deps|package|all} [--arch aarch64|x86_64]" >&2
        exit 1
        ;;
esac
