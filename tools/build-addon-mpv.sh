#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Builds self-contained `media-mpv-v1` shared addon pack for 64-bit OpenFalcon targets:
#   - librockchip_mpp.so.1 (nyanmisaka/mpp jellyfin-mpp, talks directly to /dev/mpp_service)
#   - FFmpeg 5.1.8 (libavcodec/libavformat/libavutil/libswscale/libswresample/libavfilter, rkmpp + openssl + dav1d)
#   - mpv 0.35.1 (libmpv.so.2, ALSA + libass, zero GTK/X11/Wayland/GL bloat)
#   - libmedia_kit_native_event_loop.so + libopenfalcon_mpv_bridge.so (MIT Dart FFI bridges)
#   - Debian Bookworm ARM64 closure (libssl3, libdav1d6, libass9, libasound2 + speexrate ALSA plugins)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OF_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

if [[ -n "${OF_SDK_BUILD_ROOT:-}" ]]; then
    SDK_ROOT="${OF_SDK_BUILD_ROOT}"
elif [[ -d "${OF_DIR}/../build" ]]; then
    SDK_ROOT="$(cd "${OF_DIR}/.." && pwd)/build"
else
    SDK_ROOT="${OF_DIR}/build/sdk"
fi

DL_DIR="${OF_DL_DIR:-${SDK_ROOT}/.dl}"
MPV_DL="${DL_DIR}/addon-mpv-v1"
BOOKWORM_SYSROOT="${BOOKWORM_SYSROOT:-${SDK_ROOT}/bookworm-sysroot}"
ADDON_SYSROOT="${ADDON_MPV_SYSROOT:-${SDK_ROOT}/addon-mpv-sysroot}"
PACK_DIR="${ADDON_MPV_PACK_DIR:-${OF_DIR}/build/addon-mpv-v1-pack}"
FLUTTER_PACK_DIR="${FLUTTER_V1_PACK_DIR:-${OF_DIR}/build/compat-flutter-v1-pack}"

PACKAGES_XZ_URL="https://deb.debian.org/debian/dists/bookworm/main/binary-arm64/Packages.xz"
MPP_URL="https://codeload.github.com/nyanmisaka/mpp/tar.gz/refs/heads/jellyfin-mpp"
FFMPEG_URL="https://ffmpeg.org/releases/ffmpeg-5.1.8.tar.xz"
MPV_URL="https://codeload.github.com/mpv-player/mpv/tar.gz/refs/tags/v0.35.1"

dl_file() {
    local url="$1"
    local dst="$2"
    mkdir -p "$(dirname "${dst}")"
    if [[ ! -s "${dst}" ]]; then
        echo "[addon-mpv-v1] Downloading $(basename "${dst}")..."
        curl -fsSL --retry 3 -o "${dst}.tmp" "${url}"
        mv -f "${dst}.tmp" "${dst}"
    fi
}

prepare_sysroot() {
    if [[ ! -f "${BOOKWORM_SYSROOT}/lib/aarch64-linux-gnu/libc.so.6" ]]; then
        "${SCRIPT_DIR}/build-compat-flutter.sh" deps --arch aarch64
    fi
    if [[ -f "${ADDON_SYSROOT}/.ready" ]]; then
        echo "[addon-mpv-v1] Reusing sysroot at ${ADDON_SYSROOT}"
        return 0
    fi

    echo "[addon-mpv-v1] Preparing Bookworm arm64 cross-sysroot at ${ADDON_SYSROOT}..."
    rm -rf "${ADDON_SYSROOT}"
    cp -a "${BOOKWORM_SYSROOT}" "${ADDON_SYSROOT}"
    mkdir -p "${MPV_DL}/debs"
    dl_file "${PACKAGES_XZ_URL}" "${MPV_DL}/Packages.xz"

    python3 - "${MPV_DL}/Packages.xz" "${MPV_DL}/debs" "${ADDON_SYSROOT}" <<'PYEOF'
import hashlib, lzma, os, re, shutil, subprocess, sys, tempfile, urllib.request

pkg_xz, deb_dir, sysroot = sys.argv[1:4]
raw = lzma.open(pkg_xz, "rt", encoding="utf-8", errors="replace").read()

packages = {}
for stanza in raw.split("\n\n"):
    rec = {}
    for line in stanza.splitlines():
        if line and not line.startswith(" ") and ": " in line:
            k, v = line.split(": ", 1)
            rec[k] = v
    name = rec.get("Package")
    if name:
        packages[name] = rec

skip = {
    "libc6", "libc6-dev", "libc-dev", "linux-libc-dev", "libcrypt-dev",
    "libnsl-dev", "libtirpc-dev", "libc-bin", "gcc-12-base", "libgcc-s1",
    "libstdc++6", "debconf", "dpkg", "init-system-helpers", "perl-base",
    "base-files", "multiarch-support", "install-info", "pkg-config", "pkgconf",
}
runtime_seeds = [
    "libssl3", "libssl-dev",
    "libdav1d6", "libdav1d-dev",
    "libass9", "libass-dev",
    "libfribidi0", "libfribidi-dev",
    "libharfbuzz0b", "libharfbuzz-dev",
    "libfreetype6", "libfreetype-dev",
    "libfontconfig1", "libfontconfig1-dev",
    "libexpat1", "libexpat1-dev",
    "libpng16-16", "libpng-dev",
    "zlib1g", "zlib1g-dev",
    "libbrotli1", "libbrotli-dev",
    "libdrm2", "libdrm-dev",
    "libasound2", "libasound2-dev", "libasound2-plugins", "libspeexdsp1",
]
# Prefer Bookworm package aliases if any differ
needed = set()
stack = []
for s in runtime_seeds:
    if s in packages:
        stack.append(s)
    elif s == "libfontconfig1-dev" and "libfontconfig-dev" in packages:
        stack.append("libfontconfig-dev")

while stack:
    p = stack.pop()
    if p in needed or p in skip or p not in packages:
        continue
    needed.add(p)
    deps_raw = packages[p].get("Depends", "")
    # Recurse -dev -> -dev/lib* dependencies so .pc Requires.private resolve, without pulling X11/tools.
    is_dev = p.endswith("-dev")
    for clause in deps_raw.split(","):
        cands = []
        for alt in clause.split("|"):
            m = re.match(r"[a-z0-9+.-]+", alt.strip())
            if m:
                cands.append(m.group(0))
        chosen = next((c for c in cands if c in packages or c in skip), None)
        if chosen and chosen not in skip:
            if is_dev and not (chosen.endswith("-dev") or chosen.startswith("lib")):
                continue
            stack.append(chosen)

print(f"[addon-mpv-v1] Resolving {len(needed)} Bookworm arm64 packages...")
for p in sorted(needed):
    rec = packages[p]
    fn = rec["Filename"]
    sha = rec["SHA256"]
    dst = os.path.join(deb_dir, os.path.basename(fn))
    ok = os.path.isfile(dst) and hashlib.sha256(open(dst, "rb").read()).hexdigest() == sha
    if not ok:
        url = f"https://deb.debian.org/debian/{fn}"
        tmp = dst + ".part"
        subprocess.run(["curl", "-fsSL", "--retry", "3", "-o", tmp, url], check=True)
        got = hashlib.sha256(open(tmp, "rb").read()).hexdigest()
        if got != sha:
            raise RuntimeError(f"SHA256 mismatch for {fn}: {got} != {sha}")
        os.replace(tmp, dst)
    with tempfile.TemporaryDirectory() as td:
        subprocess.run(["ar", "x", dst], cwd=td, check=True)
        data_tar = next(f for f in os.listdir(td) if f.startswith("data.tar"))
        subprocess.run(["tar", "-xf", os.path.join(td, data_tar), "-C", sysroot], check=True)

# Rewrite absolute symlinks inside sysroot to relative symlinks
for root, dirs, files in os.walk(sysroot):
    for entry in dirs + files:
        fp = os.path.join(root, entry)
        if os.path.islink(fp):
            tgt = os.readlink(fp)
            if tgt.startswith("/"):
                real_tgt = os.path.join(sysroot, tgt.lstrip("/"))
                if os.path.lexists(real_tgt):
                    rel = os.path.relpath(real_tgt, os.path.dirname(fp))
                    os.unlink(fp)
                    os.symlink(rel, fp)
PYEOF
    touch "${ADDON_SYSROOT}/.ready"
}

export PKG_CONFIG_SYSROOT_DIR="${ADDON_SYSROOT}"
export PKG_CONFIG_LIBDIR="${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:${ADDON_SYSROOT}/usr/lib/pkgconfig:${ADDON_SYSROOT}/usr/share/pkgconfig"
GCC_INC_DIR="$(aarch64-linux-gnu-gcc -print-file-name=include)"
ZERO_INIT_FLAGS="-fzero-init-padding-bits=all -ftrivial-auto-var-init=zero"
SYS_INC_FLAGS="-nostdinc -isystem ${GCC_INC_DIR} -isystem ${ADDON_SYSROOT}/usr/include/aarch64-linux-gnu -isystem ${ADDON_SYSROOT}/usr/include"
SYS_LD_FLAGS="--sysroot=${ADDON_SYSROOT} -B${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu -L${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu -L${ADDON_SYSROOT}/lib/aarch64-linux-gnu -Wl,-rpath-link,${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu:${ADDON_SYSROOT}/lib/aarch64-linux-gnu"

build_mpp() {
    if [[ -f "${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/librockchip_mpp.so.1" ]]; then
        echo "[addon-mpv-v1] Reusing librockchip_mpp in sysroot"
        return 0
    fi
    local work="${SDK_ROOT}/.build-addon-mpv/mpp"
    if [[ -f "${work}/build/mpp/librockchip_mpp.so.1" ]]; then
        echo "[addon-mpv-v1] Reinstalling cached librockchip_mpp into sysroot"
        DESTDIR="${ADDON_SYSROOT}" cmake --install "${work}/build" >/dev/null
    else
        dl_file "${MPP_URL}" "${MPV_DL}/mpp-jellyfin.tar.gz"
        rm -rf "${work}"
        mkdir -p "${work}/src" "${work}/build"
        tar -xf "${MPV_DL}/mpp-jellyfin.tar.gz" -C "${work}/src"
        local src_dir
        src_dir="$(find "${work}/src" -mindepth 1 -maxdepth 1 -type d | head -n 1)"

        local sys_ld="-B${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu -L${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu -L${ADDON_SYSROOT}/lib/aarch64-linux-gnu -Wl,-rpath-link,${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu:${ADDON_SYSROOT}/lib/aarch64-linux-gnu"
        local sys_inc="-I${ADDON_SYSROOT}/usr/include/aarch64-linux-gnu -isystem ${ADDON_SYSROOT}/usr/include/aarch64-linux-gnu -isystem ${ADDON_SYSROOT}/usr/include"

        cmake -S "${src_dir}" -B "${work}/build" \
            -DCMAKE_SYSTEM_NAME=Linux \
            -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
            -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
            -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
            -DCMAKE_SYSROOT="${ADDON_SYSROOT}" \
            -DCMAKE_C_FLAGS="${sys_inc} -B${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu -O2 ${ZERO_INIT_FLAGS}" \
            -DCMAKE_CXX_FLAGS="${sys_inc} -B${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu -O2 ${ZERO_INIT_FLAGS}" \
            -DCMAKE_EXE_LINKER_FLAGS="${sys_ld}" \
            -DCMAKE_SHARED_LINKER_FLAGS="${sys_ld}" \
            -DCMAKE_FIND_ROOT_PATH="${ADDON_SYSROOT}" \
            -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
            -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
            -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
            -DCMAKE_INSTALL_PREFIX=/usr \
            -DCMAKE_INSTALL_LIBDIR=lib/aarch64-linux-gnu \
            -DHAVE_DRM=ON \
            -DBUILD_SHARED_LIBS=ON \
            -DBUILD_TEST=OFF
        cmake --build "${work}/build" --parallel
        DESTDIR="${ADDON_SYSROOT}" cmake --install "${work}/build" >/dev/null
    fi
    # Ensure lib/aarch64-linux-gnu/pkgconfig/rockchip_mpp.pc exists
    if [[ ! -f "${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig/rockchip_mpp.pc" ]]; then
        cat > "${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig/rockchip_mpp.pc" <<'EOF'
prefix=/usr
libdir=${prefix}/lib/aarch64-linux-gnu
includedir=${prefix}/include

Name: rockchip_mpp
Description: Rockchip Media Process Platform
Version: 1.5.0
Libs: -L${libdir} -lrockchip_mpp
Cflags: -I${includedir}
EOF
    fi
}

patch_ffmpeg_rkmpp() {
    local src_dir="$1"
    python3 - "${src_dir}/libavcodec/rkmppdec.c" <<'PYEOF'
import sys

path = sys.argv[1]
with open(path, "r", encoding="utf-8") as f:
    src = f.read()

repls = [
    (
        "#define FRAMEGROUP_MAX_FRAMES   16",
        "#define FRAMEGROUP_MAX_FRAMES   24",
    ),
    (
        "    switch (mppformat) {",
        "    switch (mppformat & MPP_FRAME_FMT_MASK) {",
    ),
    (
        """    // make decode calls blocking with a timeout
    paramS32 = MPP_POLL_BLOCK;
    ret = decoder->mpi->control(decoder->ctx, MPP_SET_OUTPUT_BLOCK, &paramS32);
    if (ret != MPP_OK) {
        av_log(avctx, AV_LOG_ERROR, "Failed to set blocking mode on MPI (code = %d).\\n", ret);
        ret = AVERROR_UNKNOWN;
        goto fail;
    }

    paramS64 = RECEIVE_FRAME_TIMEOUT;
    ret = decoder->mpi->control(decoder->ctx, MPP_SET_OUTPUT_BLOCK_TIMEOUT, &paramS64);
    if (ret != MPP_OK) {
        av_log(avctx, AV_LOG_ERROR, "Failed to set block timeout on MPI (code = %d).\\n", ret);
        ret = AVERROR_UNKNOWN;
        goto fail;
    }""",
        """    paramS64 = 5;
    ret = decoder->mpi->control(decoder->ctx, MPP_SET_OUTPUT_TIMEOUT, &paramS64);
    if (ret != MPP_OK) {
        av_log(avctx, AV_LOG_ERROR, "Failed to set output timeout on MPI (code = %d).\\n", ret);
        ret = AVERROR_UNKNOWN;
        goto fail;
    }""",
    ),
    (
        """static int rkmpp_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    RKMPPDecodeContext *rk_context = avctx->priv_data;
    RKMPPDecoder *decoder = (RKMPPDecoder *)rk_context->decoder_ref->data;
    int ret = MPP_NOK;
    AVPacket pkt = {0};
    RK_S32 usedslots, freeslots;

    if (!decoder->eos_reached) {
        // we get the available slots in decoder
        ret = decoder->mpi->control(decoder->ctx, MPP_DEC_GET_STREAM_COUNT, &usedslots);
        if (ret != MPP_OK) {
            av_log(avctx, AV_LOG_ERROR, "Failed to get decoder used slots (code = %d).\\n", ret);
            return ret;
        }

        freeslots = INPUT_MAX_PACKETS - usedslots;
        if (freeslots > 0) {
            ret = ff_decode_get_packet(avctx, &pkt);
            if (ret < 0 && ret != AVERROR_EOF) {
                return ret;
            }

            ret = rkmpp_send_packet(avctx, &pkt);
            av_packet_unref(&pkt);

            if (ret < 0) {
                av_log(avctx, AV_LOG_ERROR, "Failed to send packet to decoder (code = %d)\\n", ret);
                return ret;
            }
        }

        // make sure we keep decoder full
        if (freeslots > 1)
            return AVERROR(EAGAIN);
    }

    return rkmpp_retrieve_frame(avctx, frame);
}""",
        """static int rkmpp_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    RKMPPDecodeContext *rk_context = avctx->priv_data;
    RKMPPDecoder *decoder = (RKMPPDecoder *)rk_context->decoder_ref->data;
    int ret = MPP_NOK;
    AVPacket pkt = {0};
    RK_S32 usedslots = 0;

    ret = rkmpp_retrieve_frame(avctx, frame);
    if (ret != AVERROR(EAGAIN))
        return ret;

    if (!decoder->eos_reached) {
        ret = decoder->mpi->control(decoder->ctx, MPP_DEC_GET_STREAM_COUNT, &usedslots);
        if (ret != MPP_OK) {
            av_log(avctx, AV_LOG_ERROR, "Failed to get decoder used slots (code = %d).\\n", ret);
            return ret;
        }

        if (usedslots >= INPUT_MAX_PACKETS)
            return AVERROR(EAGAIN);

        ret = ff_decode_get_packet(avctx, &pkt);
        if (ret < 0 && ret != AVERROR_EOF)
            return ret;

        ret = rkmpp_send_packet(avctx, &pkt);
        av_packet_unref(&pkt);

        if (ret < 0) {
            if (ret != AVERROR(EAGAIN))
                av_log(avctx, AV_LOG_ERROR, "Failed to send packet to decoder (code = %d)\\n", ret);
            return ret;
        }

        return rkmpp_retrieve_frame(avctx, frame);
    }

    for (int i = 0; i < 20; i++) {
        ret = rkmpp_retrieve_frame(avctx, frame);
        if (ret != AVERROR(EAGAIN))
            return ret;
    }
    return AVERROR_EOF;
}""",
    ),
]

for old, new in repls:
    if old not in src:
        raise RuntimeError(f"rkmppdec.c pattern not found: {old[:80]!r}")
    src = src.replace(old, new, 1)

with open(path, "w", encoding="utf-8") as f:
    f.write(src)
PYEOF
}

build_ffmpeg() {
    if [[ -f "${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/libavcodec.so.59" && \
          -f "${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/libavformat.so.59" ]]; then
        echo "[addon-mpv-v1] Reusing FFmpeg 5.1.8 in sysroot"
        return 0
    fi
    local work="${SDK_ROOT}/.build-addon-mpv/ffmpeg"
    if [[ -f "${work}/ffmpeg-5.1.8/libavcodec/libavcodec.so.59" ]]; then
        echo "[addon-mpv-v1] Reinstalling cached FFmpeg 5.1.8 into sysroot"
        make -C "${work}/ffmpeg-5.1.8" DESTDIR="${ADDON_SYSROOT}" install >/dev/null
        return 0
    fi
    dl_file "${FFMPEG_URL}" "${MPV_DL}/ffmpeg-5.1.8.tar.xz"
    rm -rf "${work}"
    mkdir -p "${work}"
    tar -xf "${MPV_DL}/ffmpeg-5.1.8.tar.xz" -C "${work}"
    local src_dir="${work}/ffmpeg-5.1.8"
    patch_ffmpeg_rkmpp "${src_dir}"

    (
        cd "${src_dir}"
        ./configure \
            --prefix=/usr \
            --libdir=/usr/lib/aarch64-linux-gnu \
            --enable-cross-compile \
            --cross-prefix=aarch64-linux-gnu- \
            --arch=aarch64 \
            --target-os=linux \
            --sysroot="${ADDON_SYSROOT}" \
            --pkg-config=pkg-config \
            --extra-cflags="-O2 ${ZERO_INIT_FLAGS} --sysroot=${ADDON_SYSROOT} ${SYS_INC_FLAGS}" \
            --extra-ldflags="${SYS_LD_FLAGS}" \
            --enable-shared --disable-static \
            --disable-programs --disable-doc --disable-debug \
            --disable-encoders --disable-muxers --disable-avdevice --disable-postproc \
            --enable-version3 --enable-openssl --enable-zlib \
            --enable-libdav1d --enable-libdrm --enable-rkmpp
        make -j"$(nproc)"
        make DESTDIR="${ADDON_SYSROOT}" install >/dev/null
    )
}

patch_mpv_rga() {
    local src_dir="$1"
    cp -f "${OF_DIR}/tools/patches/libmpv_sw_rga2.c" "${src_dir}/video/out/libmpv_sw.c"
}

build_mpv() {
    if [[ "${OF_FORCE_REBUILD_MPV:-0}" != "1" && \
          -f "${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/libmpv.so.2" && \
          ! "${OF_DIR}/tools/patches/libmpv_sw_rga2.c" -nt "${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/libmpv.so.2" ]]; then
        echo "[addon-mpv-v1] Reusing libmpv.so.2 in sysroot"
        return 0
    fi
    local work="${SDK_ROOT}/.build-addon-mpv/mpv"
    if [[ "${OF_FORCE_REBUILD_MPV:-0}" != "clean" && -f "${work}/build/build.ninja" && -d "${work}/mpv-0.35.1" ]]; then
        echo "[addon-mpv-v1] Rebuilding libmpv.so.2 with updated libmpv_sw_rga2.c..."
        patch_mpv_rga "${work}/mpv-0.35.1"
        ninja -C "${work}/build" -j"$(nproc)"
        DESTDIR="${ADDON_SYSROOT}" ninja -C "${work}/build" install >/dev/null
        return 0
    fi
    dl_file "${MPV_URL}" "${MPV_DL}/mpv-0.35.1.tar.gz"
    rm -rf "${work}"
    mkdir -p "${work}"
    tar -xf "${MPV_DL}/mpv-0.35.1.tar.gz" -C "${work}"
    local src_dir="${work}/mpv-0.35.1"
    patch_mpv_rga "${src_dir}"

    cat > "${work}/cross-aarch64.ini" <<EOF
[binaries]
c = ['aarch64-linux-gnu-gcc', '--sysroot=${ADDON_SYSROOT}', '-B${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu', '-nostdinc', '-isystem', '${GCC_INC_DIR}', '-isystem', '${ADDON_SYSROOT}/usr/include/aarch64-linux-gnu', '-isystem', '${ADDON_SYSROOT}/usr/include', '-fzero-init-padding-bits=all', '-ftrivial-auto-var-init=zero']
cpp = ['aarch64-linux-gnu-g++', '--sysroot=${ADDON_SYSROOT}', '-B${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu', '-nostdinc', '-isystem', '${GCC_INC_DIR}', '-isystem', '${ADDON_SYSROOT}/usr/include/aarch64-linux-gnu', '-isystem', '${ADDON_SYSROOT}/usr/include', '-fzero-init-padding-bits=all', '-ftrivial-auto-var-init=zero']
ar = 'aarch64-linux-gnu-ar'
strip = 'aarch64-linux-gnu-strip'
pkg-config = 'pkg-config'

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'

[built-in options]
c_args = ['-O2', '-fzero-init-padding-bits=all', '-ftrivial-auto-var-init=zero']
c_link_args = ['-L${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu', '-L${ADDON_SYSROOT}/lib/aarch64-linux-gnu', '-Wl,-rpath-link,${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu:${ADDON_SYSROOT}/lib/aarch64-linux-gnu']
EOF

    meson setup "${work}/build" "${src_dir}" \
        --cross-file "${work}/cross-aarch64.ini" \
        --prefix=/usr \
        --libdir=lib/aarch64-linux-gnu \
        -Dbuildtype=release \
        -Dlibmpv=true \
        -Dcplayer=false \
        -Dtests=false \
        -Dmanpage-build=disabled \
        -Dhtml-build=disabled \
        -Dpdf-build=disabled \
        -Dlua=disabled \
        -Djavascript=disabled \
        -Dx11=disabled \
        -Dwayland=disabled \
        -Dgl=disabled \
        -Degl=disabled \
        -Degl-wayland=disabled \
        -Dvulkan=disabled \
        -Ddrm=disabled \
        -Dgbm=disabled \
        -Djpeg=disabled \
        -Dvaapi=disabled \
        -Dvdpau=disabled \
        -Dxv=disabled \
        -Dlibplacebo=disabled \
        -Dalsa=enabled \
        -Dlibarchive=disabled \
        -Ddvdnav=disabled \
        -Dcdda=disabled \
        -Dsdl2=disabled \
        -Dpulse=disabled \
        -Dpipewire=disabled \
        -Djack=disabled
    ninja -C "${work}/build" -j"$(nproc)"
    DESTDIR="${ADDON_SYSROOT}" ninja -C "${work}/build" install >/dev/null
}

build_ffi_bridges() {
    local work="${SDK_ROOT}/.build-addon-mpv/bridges"
    mkdir -p "${work}"

    local dart_inc=""
    for cand in "${DL_DIR}"/flutter-sdk-*/flutter/bin/cache/dart-sdk/include; do
        if [[ -f "${cand}/dart_native_api.h" ]]; then
            dart_inc="${cand}"
            break
        fi
    done
    if [[ -z "${dart_inc}" ]]; then
        echo "[addon-mpv-v1] ERROR: Cannot find dart-sdk/include under ${DL_DIR}" >&2
        exit 1
    fi

    cat > "${work}/media_kit_native_event_loop.c" <<'EOF'
/* SPDX-License-Identifier: MIT */
#include <stdint.h>
#include <stdio.h>
#include <mpv/client.h>
#include "dart_native_api.h"

typedef bool (*OfDartPostCObjectFn)(Dart_Port, Dart_CObject*);
static OfDartPostCObjectFn g_post_c_object = NULL;
static Dart_Port g_send_port = 0;

void MediaKitEventLoopHandlerInitialize(void *post_c_object, int64_t send_port) {
    g_post_c_object = (OfDartPostCObjectFn)post_c_object;
    g_send_port = (Dart_Port)send_port;
}

void MediaKitEventLoopHandlerCallback(void *context) {
    if (g_send_port == 0 || !g_post_c_object) return;
    Dart_CObject obj;
    obj.type = Dart_CObject_kInt64;
    obj.value.as_int64 = (int64_t)(uintptr_t)context;
    (void)g_post_c_object(g_send_port, &obj);
}
EOF

    cat > "${work}/openfalcon_mpv_bridge.c" <<'EOF'
/* SPDX-License-Identifier: MIT */
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include "dart_native_api.h"

typedef bool (*OfDartPostCObjectFn)(Dart_Port, Dart_CObject*);
static OfDartPostCObjectFn g_post_c_object = NULL;

struct OfMpvSwBridge {
    mpv_render_context *render_ctx;
    Dart_Port send_port;
    atomic_int notify_pending;
};

void of_mpv_bridge_init_dart(void *post_c_object_fn) {
    g_post_c_object = (OfDartPostCObjectFn)post_c_object_fn;
}

static void on_mpv_update(void *userdata) {
    struct OfMpvSwBridge *b = (struct OfMpvSwBridge *)userdata;
    if (!b || !g_post_c_object || b->send_port == 0) return;
    int expected = 0;
    if (atomic_compare_exchange_strong(&b->notify_pending, &expected, 1)) {
        Dart_CObject obj;
        obj.type = Dart_CObject_kInt64;
        obj.value.as_int64 = 1;
        if (!g_post_c_object(b->send_port, &obj)) {
            atomic_store(&b->notify_pending, 0);
        }
    }
}

void *of_mpv_sw_create(void *mpv_ctx, int64_t dart_send_port) {
    if (!mpv_ctx) return NULL;
    mpv_handle *mpv = (mpv_handle *)mpv_ctx;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, (void *)MPV_RENDER_API_TYPE_SW},
        {MPV_RENDER_PARAM_INVALID, NULL},
    };
    mpv_render_context *rctx = NULL;
    if (mpv_render_context_create(&rctx, mpv, params) < 0 || !rctx) {
        return NULL;
    }
    struct OfMpvSwBridge *b = (struct OfMpvSwBridge *)calloc(1, sizeof(*b));
    b->render_ctx = rctx;
    b->send_port = (Dart_Port)dart_send_port;
    atomic_init(&b->notify_pending, 0);
    mpv_render_context_set_update_callback(rctx, on_mpv_update, b);
    return b;
}

int of_mpv_sw_render_bgra(void *bridge_ctx, int width, int height, uint8_t *out_bgra) {
    struct OfMpvSwBridge *b = (struct OfMpvSwBridge *)bridge_ctx;
    if (!b || !b->render_ctx || width <= 0 || height <= 0 || !out_bgra) return -1;
    atomic_store(&b->notify_pending, 0);
    uint64_t flags = mpv_render_context_update(b->render_ctx);
    if (!(flags & MPV_RENDER_UPDATE_FRAME)) {
        return 1;
    }
    int size[2] = {width, height};
    size_t stride = (size_t)width * 4u;
    int block_for_target = 0;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_SW_SIZE, size},
        {MPV_RENDER_PARAM_SW_FORMAT, (void *)"bgra"},
        {MPV_RENDER_PARAM_SW_STRIDE, &stride},
        {MPV_RENDER_PARAM_SW_POINTER, out_bgra},
        {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block_for_target},
        {MPV_RENDER_PARAM_INVALID, NULL},
    };
    int rc = mpv_render_context_render(b->render_ctx, params);
    if (rc == 0) {
        mpv_render_context_report_swap(b->render_ctx);
    }
    return rc;
}

void of_mpv_sw_destroy(void *bridge_ctx) {
    struct OfMpvSwBridge *b = (struct OfMpvSwBridge *)bridge_ctx;
    if (!b) return;
    if (b->render_ctx) {
        mpv_render_context_set_update_callback(b->render_ctx, NULL, NULL);
        mpv_render_context_free(b->render_ctx);
        b->render_ctx = NULL;
    }
    free(b);
}
EOF

    local common_flags=(
        "--sysroot=${ADDON_SYSROOT}"
        "-B${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu"
        "-L${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu"
        "-L${ADDON_SYSROOT}/lib/aarch64-linux-gnu"
        "-Wl,-rpath-link,${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu:${ADDON_SYSROOT}/lib/aarch64-linux-gnu"
        "-nostdinc"
        "-isystem" "${GCC_INC_DIR}"
        "-isystem" "${ADDON_SYSROOT}/usr/include/aarch64-linux-gnu"
        "-isystem" "${ADDON_SYSROOT}/usr/include"
        "-I${dart_inc}"
        "-O2" "-fPIC" "-DPIC=1" "-shared"
        "-fzero-init-padding-bits=all" "-ftrivial-auto-var-init=zero"
    )
    aarch64-linux-gnu-gcc "${common_flags[@]}" \
        "${work}/media_kit_native_event_loop.c" \
        -Wl,-soname,libmedia_kit_native_event_loop.so \
        -lmpv -o "${work}/libmedia_kit_native_event_loop.so"

    aarch64-linux-gnu-gcc "${common_flags[@]}" \
        "${work}/openfalcon_mpv_bridge.c" \
        -Wl,-soname,libopenfalcon_mpv_bridge.so \
        -lmpv -o "${work}/libopenfalcon_mpv_bridge.so"

    aarch64-linux-gnu-gcc \
        "--sysroot=${ADDON_SYSROOT}" \
        "-B${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu" \
        "-L${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu" \
        "-L${ADDON_SYSROOT}/lib/aarch64-linux-gnu" \
        "-Wl,-rpath-link,${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu:${ADDON_SYSROOT}/lib/aarch64-linux-gnu" \
        "-nostdinc" \
        "-isystem" "${GCC_INC_DIR}" \
        "-isystem" "${ADDON_SYSROOT}/usr/include/aarch64-linux-gnu" \
        "-isystem" "${ADDON_SYSROOT}/usr/include" \
        "-O2" "-fPIC" "-DPIC=1" "-shared" \
        "-fzero-init-padding-bits=all" "-ftrivial-auto-var-init=zero" \
        "${OF_DIR}/src/hal/alsa_pcm_ofshm.c" \
        -Wl,-soname,libasound_module_pcm_ofshm.so \
        -lasound -o "${work}/libasound_module_pcm_ofshm.so"
}

package_pack() {
    prepare_sysroot
    build_mpp
    build_ffmpeg
    build_mpv
    build_ffi_bridges

    if [[ ! -d "${FLUTTER_PACK_DIR}/lib" ]]; then
        echo "[addon-mpv-v1] Building compat-flutter-v1-pack first for base closure diff..."
        make -C "${OF_DIR}" compat-flutter-v1-pack
    fi

    local stage_dir="${PACK_DIR}.staging"
    local bridge_work="${SDK_ROOT}/.build-addon-mpv/bridges"
    rm -rf "${stage_dir}"
    mkdir -p "${stage_dir}/lib/alsa-lib" "${stage_dir}/share/licenses"

    cp -f "${bridge_work}/libmedia_kit_native_event_loop.so" "${stage_dir}/lib/"
    cp -f "${bridge_work}/libopenfalcon_mpv_bridge.so" "${stage_dir}/lib/"
    chmod 0755 "${stage_dir}/lib/"*.so
    cp -f "${bridge_work}/libasound_module_pcm_ofshm.so" "${stage_dir}/lib/alsa-lib/"
    chmod 0755 "${stage_dir}/lib/alsa-lib/libasound_module_pcm_ofshm.so"

    # Copy speexrate ALSA plugin modules needed by P5 / X6P /etc/asound.conf
    for mod in "${ADDON_SYSROOT}/usr/lib/aarch64-linux-gnu/alsa-lib/"libasound_module_rate_speexrate*.so; do
        if [[ -e "${mod}" ]]; then
            cp -a "${mod}" "${stage_dir}/lib/alsa-lib/"
        fi
    done
    chmod 0755 "${stage_dir}/lib/alsa-lib/"*.so 2>/dev/null || true

    python3 - "${stage_dir}" "${ADDON_SYSROOT}" "${FLUTTER_PACK_DIR}/lib" <<'PYEOF'
import os, shutil, subprocess, sys

stage_dir, sysroot, base_flutter_lib = sys.argv[1:4]
lib_dst = os.path.join(stage_dir, "lib")
search_dirs = [
    os.path.join(sysroot, "usr/lib/aarch64-linux-gnu"),
    os.path.join(sysroot, "lib/aarch64-linux-gnu"),
    os.path.join(sysroot, "usr/lib"),
]
base_libs = set(os.listdir(base_flutter_lib)) if os.path.isdir(base_flutter_lib) else set()

def find_lib(soname):
    for d in search_dirs:
        cand = os.path.join(d, soname)
        if os.path.exists(cand):
            return cand
    return None

def copy_soname(soname):
    if soname in base_libs:
        return []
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
    out = subprocess.check_output(["aarch64-linux-gnu-readelf", "-d", real_dst], text=True)
    needed = []
    for line in out.splitlines():
        if "(NEEDED)" in line and "[" in line and "]" in line:
            needed.append(line.split("[", 1)[1].split("]", 1)[0])
    return needed

queue = [
    "libmpv.so.2",
    "libmpv.so",
    "librockchip_mpp.so.1",
    "libasound.so.2",
]
# Seed from bridges and alsa-lib plugins
seed_bins = [
    os.path.join(lib_dst, "libmedia_kit_native_event_loop.so"),
    os.path.join(lib_dst, "libopenfalcon_mpv_bridge.so"),
]
alsa_dir = os.path.join(lib_dst, "alsa-lib")
for f in sorted(os.listdir(alsa_dir)):
    fp = os.path.join(alsa_dir, f)
    if not os.path.islink(fp) and os.path.isfile(fp):
        seed_bins.append(fp)

for sb in seed_bins:
    out = subprocess.check_output(["aarch64-linux-gnu-readelf", "-d", sb], text=True)
    for line in out.splitlines():
        if "(NEEDED)" in line and "[" in line and "]" in line:
            queue.append(line.split("[", 1)[1].split("]", 1)[0])

seen = set()
while queue:
    soname = queue.pop(0)
    if soname in seen or soname in base_libs:
        continue
    seen.add(soname)
    for dep in copy_soname(soname):
        if dep not in seen:
            queue.append(dep)

# Strip regular ELF files in lib_dst and alsa_dir
for root, _, files in os.walk(lib_dst):
    for f in files:
        fp = os.path.join(root, f)
        if os.path.islink(fp) or not os.path.isfile(fp):
            continue
        with open(fp, "rb") as rf:
            if rf.read(4) == b"\x7fELF":
                subprocess.run(["aarch64-linux-gnu-strip", "--strip-unneeded", fp], check=False)

# Place bundled librockchip_mpp in lib/fallback/ so vendor /usr/lib/librockchip_mpp.so.1
# (matching the running kernel's /dev/mpp_service VPU client table) wins when present.
fallback_dir = os.path.join(lib_dst, "fallback")
os.makedirs(fallback_dir, exist_ok=True)
for f in list(os.listdir(lib_dst)):
    if f.startswith("librockchip_mpp.so"):
        shutil.move(os.path.join(lib_dst, f), os.path.join(fallback_dir, f))

# Verify 100% DT_NEEDED closure across (addon lib_dst | fallback_dir | base_flutter_lib)
avail = set(os.listdir(lib_dst)) | set(os.listdir(fallback_dir)) | base_libs
missing = []
for root, _, files in os.walk(lib_dst):
    for f in sorted(files):
        fp = os.path.join(root, f)
        if os.path.islink(fp) or not os.path.isfile(fp):
            continue
        with open(fp, "rb") as rf:
            if rf.read(4) != b"\x7fELF":
                continue
        out = subprocess.check_output(["aarch64-linux-gnu-readelf", "-d", fp], text=True)
        for line in out.splitlines():
            if "(NEEDED)" in line and "[" in line and "]" in line:
                dep = line.split("[", 1)[1].split("]", 1)[0]
                if dep not in avail:
                    missing.append((os.path.relpath(fp, stage_dir), dep))
if missing:
    raise RuntimeError(f"Unresolved DT_NEEDED in media-mpv-v1 pack: {missing}")

print(f"[addon-mpv-v1] Verified closure ({len(os.listdir(lib_dst))} addon entries + compat-flutter-v1 base).")
PYEOF

    cat > "${stage_dir}/addon.json" <<'EOF'
{
  "addon_id": "media-mpv-v1",
  "arch": "aarch64",
  "ffmpeg": "5.1.8",
  "mpv": "0.35.1",
  "mpp": "jellyfin-mpp",
  "features": ["rkmpp-copy", "rga2-dmabuf-blit", "openssl", "dav1d", "libass", "alsa-speexrate", "sw-bgra-bridge"]
}
EOF

    rm -rf "${PACK_DIR}"
    mv "${stage_dir}" "${PACK_DIR}"
    echo "[addon-mpv-v1] Packaged self-contained addon at ${PACK_DIR}:"
    du -sh "${PACK_DIR}"
}

package_pack
