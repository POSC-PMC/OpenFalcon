#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Self-contained 32-bit compatibility sub-engine dependency builder & runtime packager
# for 64-bit OpenFalcon targets (currently armv7 uClibc-ng; pre-wired for armv7 glibc).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OF_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

ABI="${COMPAT32_ABI:-uclibc}"
MODE="${1:-all}"
if [[ "${MODE}" == "--deps" ]]; then MODE="deps"; fi
if [[ "${MODE}" == "--package" ]]; then MODE="package"; fi
if [[ "${MODE}" == "--all" || "${MODE}" == "build" ]]; then MODE="all"; fi

# Auto-detect shared cross-SDK build cache (reusing ../build if present without tying to OpenPenOS)
if [[ -n "${OF_SDK_BUILD_ROOT:-}" ]]; then
    SDK_ROOT="${OF_SDK_BUILD_ROOT}"
elif [[ -d "${OF_DIR}/../build/r3-toolchain" || -x "${OF_DIR}/../scripts/setup-r3-sdk.sh" ]]; then
    SDK_ROOT="$(cd "${OF_DIR}/.." && pwd)/build"
else
    SDK_ROOT="${OF_DIR}/build/sdk"
fi

DL_DIR="${OF_DL_DIR:-${SDK_ROOT}/.dl}"
DEBIAN_MIRROR="${DEBIAN_MIRROR:-https://mirrors.tuna.tsinghua.edu.cn/debian/pool/main}"

dl_pkg() {
    local subpath="$1"
    local filename
    filename="$(basename "${subpath}")"
    local local_name="${filename//%2B/+}"
    mkdir -p "${DL_DIR}"
    if [[ ! -s "${DL_DIR}/${local_name}" ]]; then
        echo "[compat32-${ABI}] Downloading ${local_name}..."
        curl -fsSL --retry 2 -o "${DL_DIR}/${local_name}.tmp" "${DEBIAN_MIRROR}/${subpath}"
        mv -f "${DL_DIR}/${local_name}.tmp" "${DL_DIR}/${local_name}"
    fi
}

verify_pack_closure() {
    local pack_dir="$1"
    local readelf_bin="$2"
    python3 - "${pack_dir}" "${readelf_bin}" <<'PYEOF'
import os
import subprocess
import sys

pack_dir, readelf_bin = sys.argv[1:3]
lib_dir = os.path.join(pack_dir, "lib")
bin_path = os.path.join(pack_dir, "bin", "miniapp32")

if not os.path.isfile(bin_path):
    raise RuntimeError(f"Missing {bin_path}")

avail = set(os.listdir(lib_dir))
targets = [bin_path]
for name in sorted(avail):
    fp = os.path.join(lib_dir, name)
    if os.path.islink(fp):
        target = os.readlink(fp)
        if os.path.isabs(target) or ".." in target.split("/"):
            raise RuntimeError(f"Non-local symlink in compat32 pack: {name} -> {target}")
        if not os.path.exists(fp):
            raise RuntimeError(f"Broken symlink in compat32 pack: {name} -> {target}")
        continue
    if os.path.isfile(fp):
        with open(fp, "rb") as rf:
            if rf.read(4) == b"\x7fELF":
                targets.append(fp)

missing = []
for fp in targets:
    out = subprocess.check_output([readelf_bin, "-d", fp], text=True)
    for line in out.splitlines():
        if "(NEEDED)" in line and "[" in line and "]" in line:
            dep = line.split("[", 1)[1].split("]", 1)[0]
            if dep not in avail:
                missing.append((os.path.relpath(fp, pack_dir), dep))

if missing:
    raise RuntimeError(f"Unresolved DT_NEEDED in compat32 pack: {missing}")

print(f"[compat32] Verified ELF DT_NEEDED closure across {len(targets)} binaries ({len(avail)} lib entries).")
PYEOF
}

build_uclibc_deps() {
    local tc_dir="${R3_TOOLCHAIN_DIR:-${SDK_ROOT}/r3-toolchain}"
    local sysroot="${R3_SYSROOT:-${SDK_ROOT}/r3-sysroot}"
    local deps_dir="${R3_DEPS_DIR:-${SDK_ROOT}/r3-deps}"
    local src_dir="${SDK_ROOT}/.compat32-uclibc-src"

    if [[ ! -x "${tc_dir}/bin/arm-linux-gcc" || ! -f "${sysroot}/lib/libc.so.0" || ! -f "${deps_dir}/lib/libcairo.a" ]]; then
        if [[ -x "${OF_DIR}/../scripts/setup-r3-sdk.sh" ]]; then
            "${OF_DIR}/../scripts/setup-r3-sdk.sh"
        else
            echo "[compat32-uclibc] ERROR: Missing R3 uClibc toolchain/sysroot at ${tc_dir} / ${sysroot}." >&2
            echo "Set R3_TOOLCHAIN_DIR, R3_SYSROOT, and R3_DEPS_DIR to your ARMv7 uClibc SDK." >&2
            exit 1
        fi
    fi

    local stamp="${deps_dir}/.compat32_libs_ready_v1"
    if [[ -f "${stamp}" && \
          -f "${deps_dir}/lib/libsqlite3.so.0.8.6" && \
          -f "${deps_dir}/lib/libcurl.so.4" && \
          -f "${deps_dir}/include/sqlite3.h" ]]; then
        echo "[compat32-uclibc] 32-bit uClibc sqlite3 & mbedTLS curl already ready at ${deps_dir}/lib"
        return 0
    fi

    local cc="${tc_dir}/bin/arm-linux-gcc"
    local ar="${tc_dir}/bin/arm-linux-ar"
    local ranlib="${tc_dir}/bin/arm-linux-ranlib"
    local readelf_bin="${tc_dir}/bin/arm-linux-readelf"
    local arch_flags="-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard"

    mkdir -p "${DL_DIR}" "${src_dir}" "${deps_dir}/lib" "${deps_dir}/include"
    dl_pkg "s/sqlite3/sqlite3_3.40.1.orig.tar.xz"
    dl_pkg "m/mbedtls/mbedtls_2.28.3.orig.tar.gz"
    dl_pkg "c/curl/curl_7.88.1.orig.tar.gz"

    rm -rf "${src_dir:?}"/*

    echo "[compat32-uclibc] Building libsqlite3.so.0.8.6..."
    tar -xf "${DL_DIR}/sqlite3_3.40.1.orig.tar.xz" -C "${src_dir}"
    local sqlite_src
    sqlite_src="$(find "${src_dir}" -maxdepth 1 -type d -name 'sqlite*' | head -n 1)"
    if [[ ! -f "${sqlite_src}/sqlite3.c" ]]; then
        mkdir -p "${src_dir}/build-sqlite-gen"
        (
            cd "${src_dir}/build-sqlite-gen"
            "${sqlite_src}/configure" --disable-tcl >/dev/null
            make -j"$(nproc)" sqlite3.c sqlite3.h >/dev/null
        )
        cp -f "${src_dir}/build-sqlite-gen/sqlite3.c" "${src_dir}/build-sqlite-gen/sqlite3.h" "${sqlite_src}/"
    fi
    # shellcheck disable=SC2086
    "${cc}" --sysroot="${sysroot}" ${arch_flags} -O2 -fPIC -shared \
        -Wl,-soname,libsqlite3.so.0 -Wl,-rpath,'$ORIGIN' \
        -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS4 -DSQLITE_ENABLE_FTS5 \
        -DSQLITE_ENABLE_JSON1 -DSQLITE_ENABLE_RTREE -DSQLITE_DEFAULT_MEMSTATUS=0 \
        "${sqlite_src}/sqlite3.c" \
        -o "${deps_dir}/lib/libsqlite3.so.0.8.6" -lpthread -ldl -lm
    ln -sfn libsqlite3.so.0.8.6 "${deps_dir}/lib/libsqlite3.so.0"
    ln -sfn libsqlite3.so.0 "${deps_dir}/lib/libsqlite3.so"
    cp -f "${sqlite_src}/sqlite3.h" "${deps_dir}/include/sqlite3.h"
    if [[ -f "${sqlite_src}/src/sqlite3ext.h" ]]; then
        cp -f "${sqlite_src}/src/sqlite3ext.h" "${deps_dir}/include/sqlite3ext.h"
    elif [[ -f "${sqlite_src}/sqlite3ext.h" ]]; then
        cp -f "${sqlite_src}/sqlite3ext.h" "${deps_dir}/include/sqlite3ext.h"
    fi

    echo "[compat32-uclibc] Building static PIC mbedTLS 2.28.3..."
    tar -xf "${DL_DIR}/mbedtls_2.28.3.orig.tar.gz" -C "${src_dir}"
    local mbed_src
    mbed_src="$(find "${src_dir}" -maxdepth 1 -type d -iname '*mbedtls*' | head -n 1)"
    cmake -S "${mbed_src}" -B "${src_dir}/build-mbedtls" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_SYSTEM_NAME=Linux \
        -DCMAKE_SYSTEM_PROCESSOR=arm \
        -DCMAKE_C_COMPILER="${cc}" \
        -DCMAKE_SYSROOT="${sysroot}" \
        -DCMAKE_C_FLAGS="${arch_flags} -O2 -fPIC -Wno-error=array-bounds -Wno-array-bounds -Wno-stringop-overflow" \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DCMAKE_INSTALL_PREFIX="${deps_dir}" \
        -DCMAKE_INSTALL_LIBDIR=lib \
        -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
        -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
        -DENABLE_TESTING=OFF \
        -DENABLE_PROGRAMS=OFF >/dev/null
    cmake --build "${src_dir}/build-mbedtls" --parallel >/dev/null
    cmake --install "${src_dir}/build-mbedtls" >/dev/null

    echo "[compat32-uclibc] Building shared libcurl.so.4 (mbedTLS + zlib)..."
    tar -xf "${DL_DIR}/curl_7.88.1.orig.tar.gz" -C "${src_dir}"
    local curl_src
    curl_src="$(find "${src_dir}" -maxdepth 1 -type d -name 'curl-*' | head -n 1)"
    mkdir -p "${src_dir}/build-curl" "${src_dir}/curl-inst"
    (
        cd "${src_dir}/build-curl"
        CC="${cc}" AR="${ar}" RANLIB="${ranlib}" \
        CFLAGS="--sysroot=${sysroot} ${arch_flags} -O2 -fPIC -I${deps_dir}/include" \
        LDFLAGS="--sysroot=${sysroot} -L${deps_dir}/lib -L${sysroot}/usr/lib -Wl,-rpath,'\$ORIGIN' -Wl,--exclude-libs,ALL" \
        LIBS="-lmbedtls -lmbedx509 -lmbedcrypto -lz" \
        "${curl_src}/configure" \
            --host=arm-buildroot-linux-uclibcgnueabihf \
            --prefix="${src_dir}/curl-inst" \
            --enable-shared \
            --disable-static \
            --disable-ldap \
            --disable-ldaps \
            --disable-rtsp \
            --disable-dict \
            --disable-telnet \
            --disable-tftp \
            --disable-pop3 \
            --disable-imap \
            --disable-smb \
            --disable-smtp \
            --disable-gopher \
            --disable-mqtt \
            --disable-manual \
            --without-libpsl \
            --without-libidn2 \
            --without-nghttp2 \
            --without-brotli \
            --without-zstd \
            --without-librtmp \
            --without-libssh2 \
            --with-zlib="${deps_dir}" \
            --with-mbedtls="${deps_dir}" \
            --with-ca-bundle=/etc/ssl/certs/ca-certificates.crt \
            --with-ca-path=/etc/ssl/certs \
            --enable-threaded-resolver \
            --enable-pthreads >/dev/null
        make -j"$(nproc)" -C lib >/dev/null
        make -C lib install >/dev/null
        make -C include install >/dev/null
    )

    cp -a "${src_dir}/curl-inst/lib/libcurl.so"* "${deps_dir}/lib/"
    cp -a "${src_dir}/curl-inst/include/curl" "${deps_dir}/include/"

    "${readelf_bin}" -d "${deps_dir}/lib/libsqlite3.so.0" | grep NEEDED
    "${readelf_bin}" -d "${deps_dir}/lib/libcurl.so.4" | grep NEEDED

    rm -rf "${src_dir}"
    touch "${stamp}"
    echo "[compat32-uclibc] Dependencies ready."
}

package_uclibc() {
    local tc_dir="${R3_TOOLCHAIN_DIR:-${SDK_ROOT}/r3-toolchain}"
    local sysroot="${R3_SYSROOT:-${SDK_ROOT}/r3-sysroot}"
    local deps_dir="${R3_DEPS_DIR:-${SDK_ROOT}/r3-deps}"
    local compat_build_dir="${COMPAT32_UCLIBC_BUILD_DIR:-${OF_DIR}/build/compat32-uclibc}"
    local pack_dir="${COMPAT32_UCLIBC_PACK_DIR:-${OF_DIR}/build/compat32-uclibc-pack}"

    for f in miniapp libquickjs.so libJQuickBase.so libjsapi_proxy.so; do
        if [[ ! -f "${compat_build_dir}/${f}" ]]; then
            echo "[compat32-uclibc] ERROR: Missing ${compat_build_dir}/${f}; run 'make compat32-uclibc' first." >&2
            exit 1
        fi
    done
    if [[ ! -f "${deps_dir}/lib/libsqlite3.so.0.8.6" || ! -f "${deps_dir}/lib/libcurl.so.4" ]]; then
        echo "[compat32-uclibc] ERROR: Missing libsqlite3/libcurl in ${deps_dir}/lib; run '$0 deps' first." >&2
        exit 1
    fi

    local strip_bin="${tc_dir}/bin/arm-linux-strip"
    local readelf_bin="${tc_dir}/bin/arm-linux-readelf"
    if [[ ! -x "${readelf_bin}" ]]; then
        readelf_bin="readelf"
    fi

    local stage_dir="${pack_dir}.staging"
    rm -rf "${stage_dir}"
    mkdir -p "${stage_dir}/bin" "${stage_dir}/lib"

    cp -f "${compat_build_dir}/miniapp" "${stage_dir}/bin/miniapp32"
    chmod 0755 "${stage_dir}/bin/miniapp32"
    cp -f "${OF_DIR}/third_party/vue2/vue.runtime.common.prod.js" "${stage_dir}/vue.runtime.common.prod.js"
    chmod 0644 "${stage_dir}/vue.runtime.common.prod.js"

    # uClibc-ng dynamic linker + single-lib C/POSIX runtime + legacy split-SONAME aliases
    cp -f "${sysroot}/lib/ld-uClibc-1.0.39.so" "${stage_dir}/lib/ld-uClibc-1.0.39.so"
    chmod 0755 "${stage_dir}/lib/ld-uClibc-1.0.39.so"
    ln -sfn ld-uClibc-1.0.39.so "${stage_dir}/lib/ld-uClibc.so.1"
    ln -sfn ld-uClibc.so.1 "${stage_dir}/lib/ld-uClibc.so.0"

    cp -f "${sysroot}/lib/libuClibc-1.0.39.so" "${stage_dir}/lib/libuClibc-1.0.39.so"
    chmod 0755 "${stage_dir}/lib/libuClibc-1.0.39.so"
    ln -sfn libuClibc-1.0.39.so "${stage_dir}/lib/libc.so.1"
    ln -sfn libc.so.1 "${stage_dir}/lib/libc.so.0"
    for split_lib in libdl libm libpthread librt libcrypt libutil; do
        ln -sfn libc.so.1 "${stage_dir}/lib/${split_lib}.so.1"
        ln -sfn libc.so.1 "${stage_dir}/lib/${split_lib}.so.0"
    done

    cp -f "${sysroot}/lib/libgcc_s.so.1" "${stage_dir}/lib/libgcc_s.so.1"
    chmod 0755 "${stage_dir}/lib/libgcc_s.so.1"
    cp -f "${sysroot}/lib/libatomic.so.1.2.0" "${stage_dir}/lib/libatomic.so.1.2.0"
    chmod 0755 "${stage_dir}/lib/libatomic.so.1.2.0"
    ln -sfn libatomic.so.1.2.0 "${stage_dir}/lib/libatomic.so.1"

    cp -f "${sysroot}/lib/libstdc++.so.6.0.28" "${stage_dir}/lib/libstdc++.so.6.0.28"
    chmod 0755 "${stage_dir}/lib/libstdc++.so.6.0.28"
    ln -sfn libstdc++.so.6.0.28 "${stage_dir}/lib/libstdc++.so.6"

    # Compression & image codec libraries from R3 sysroot
    cp -f "${sysroot}/usr/lib/libz.so.1.2.11" "${stage_dir}/lib/libz.so.1.2.11"
    chmod 0755 "${stage_dir}/lib/libz.so.1.2.11"
    ln -sfn libz.so.1.2.11 "${stage_dir}/lib/libz.so.1"

    cp -f "${sysroot}/usr/lib/libpng16.so.16.37.0" "${stage_dir}/lib/libpng16.so.16.37.0"
    chmod 0755 "${stage_dir}/lib/libpng16.so.16.37.0"
    ln -sfn libpng16.so.16.37.0 "${stage_dir}/lib/libpng16.so.16"

    cp -f "${sysroot}/usr/lib/libjpeg.so.8.2.2" "${stage_dir}/lib/libjpeg.so.8.2.2"
    chmod 0755 "${stage_dir}/lib/libjpeg.so.8.2.2"
    ln -sfn libjpeg.so.8.2.2 "${stage_dir}/lib/libjpeg.so.8"

    # Self-contained sqlite3 + mbedTLS-backed libcurl
    cp -f "${deps_dir}/lib/libsqlite3.so.0.8.6" "${stage_dir}/lib/libsqlite3.so.0.8.6"
    chmod 0755 "${stage_dir}/lib/libsqlite3.so.0.8.6"
    ln -sfn libsqlite3.so.0.8.6 "${stage_dir}/lib/libsqlite3.so.0"
    ln -sfn libsqlite3.so.0 "${stage_dir}/lib/libsqlite3.so"

    local curl_real curl_base
    curl_real="$(readlink -f "${deps_dir}/lib/libcurl.so.4")"
    curl_base="$(basename "${curl_real}")"
    cp -f "${curl_real}" "${stage_dir}/lib/${curl_base}"
    chmod 0755 "${stage_dir}/lib/${curl_base}"
    if [[ "${curl_base}" != "libcurl.so.4" ]]; then
        ln -sfn "${curl_base}" "${stage_dir}/lib/libcurl.so.4"
    fi
    ln -sfn libcurl.so.4 "${stage_dir}/lib/libcurl.so"

    # OpenFalcon 32-bit runtime shared libraries
    for so in libquickjs.so libJQuickBase.so libjsapi_proxy.so; do
        cp -f "${compat_build_dir}/${so}" "${stage_dir}/lib/${so}"
        chmod 0755 "${stage_dir}/lib/${so}"
    done

    if [[ -x "${strip_bin}" ]]; then
        "${strip_bin}" --strip-unneeded "${stage_dir}/bin/miniapp32"
        for f in "${stage_dir}/lib/"*.so*; do
            [[ -L "${f}" ]] && continue
            case "$(basename "${f}")" in
                ld-uClibc*)
                    "${strip_bin}" --strip-debug "${f}" || true
                    ;;
                *)
                    "${strip_bin}" --strip-unneeded "${f}" || true
                    ;;
            esac
        done
    fi

    verify_pack_closure "${stage_dir}" "${readelf_bin}"

    rm -rf "${pack_dir}"
    mv "${stage_dir}" "${pack_dir}"
    echo "[compat32-uclibc] Packaged self-contained runtime at ${pack_dir}:"
    du -sh "${pack_dir}"
}

case "${ABI}" in
    uclibc)
        case "${MODE}" in
            deps)
                build_uclibc_deps
                ;;
            package)
                package_uclibc
                ;;
            all)
                build_uclibc_deps
                make -C "${OF_DIR}" compat32-uclibc
                package_uclibc
                ;;
            *)
                echo "Usage: [COMPAT32_ABI=uclibc] $0 {deps|package|all}" >&2
                exit 1
                ;;
        esac
        ;;
    glibc)
        echo "[compat32-glibc] Reserved hook: compat32-glibc packaging is not enabled in this release." >&2
        exit 1
        ;;
    *)
        echo "Unsupported COMPAT32_ABI='${ABI}' (expected 'uclibc' or reserved 'glibc')" >&2
        exit 1
        ;;
esac
