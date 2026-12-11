#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Builds a Flutter v1 MiniApp project into an OpenFalcon universal .amr archive
# containing AOT libapp.so (arm64, optional x86_64), flutter_assets/, abi.json,
# manifest.json, icon, and BC_VERSION=1 stock fallback stub (app.js.bin / index.js.bin).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OF_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

ENGINE_REV="af7e796e16"
FRAMEWORK_REV="6a19cca564"
FLUTTER_VER="3.47.5"
FLUTTER_SDK_URL="https://storage.flutter-io.cn/flutter_infra_release/releases/stable/linux/flutter_linux_${FLUTTER_VER}-stable.tar.xz"

PROJ_DIR="${OF_DIR}/../openfalcon-sdk/flutter/templates/starter_flutter_strip"
FLUTTER_ROOT_OVERRIDE=""
OUT_AMR=""
WITH_HOST_X64=0
DART_DEFINES=()
NATIVE_LIBS=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --project)
            PROJ_DIR="$(cd "$2" && pwd)"
            shift 2
            ;;
        --flutter-root)
            FLUTTER_ROOT_OVERRIDE="$(cd "$2" && pwd)"
            shift 2
            ;;
        --out)
            OUT_AMR="$2"
            shift 2
            ;;
        --with-host-x64)
            WITH_HOST_X64=1
            shift
            ;;
        --dart-define)
            DART_DEFINES+=("$2")
            shift 2
            ;;
        --native-lib)
            NATIVE_LIBS+=("$2")
            shift 2
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

if [[ ! -f "${PROJ_DIR}/pubspec.yaml" || ! -f "${PROJ_DIR}/manifest.json" ]]; then
    echo "[build-flutter-amr] ERROR: Invalid Flutter MiniApp project: ${PROJ_DIR}" >&2
    exit 1
fi

if [[ -d "${OF_DIR}/../build" ]]; then
    SDK_ROOT="$(cd "${OF_DIR}/.." && pwd)/build"
else
    SDK_ROOT="${OF_DIR}/build/sdk"
fi
DL_DIR="${OF_DL_DIR:-${SDK_ROOT}/.dl}"
ENG_CACHE="${DL_DIR}/flutter-${FLUTTER_VER}-${ENGINE_REV}"
BOOKWORM_SYSROOT="${BOOKWORM_SYSROOT:-${SDK_ROOT}/bookworm-sysroot}"
FLUTTER_SDK_PARENT="${DL_DIR}/flutter-sdk-${FLUTTER_VER}"
if [[ -n "${FLUTTER_ROOT_OVERRIDE}" ]]; then
    FLUTTER_ROOT="${FLUTTER_ROOT_OVERRIDE}"
else
    FLUTTER_ROOT="${FLUTTER_SDK_PARENT}/flutter"
fi

export PUB_HOSTED_URL="${PUB_HOSTED_URL:-https://pub.dev}"
export FLUTTER_STORAGE_BASE_URL="${FLUTTER_STORAGE_BASE_URL:-https://storage.flutter-io.cn}"
export PUB_CACHE="${PUB_CACHE:-${DL_DIR}/pub-cache}"

if [[ -z "${FLUTTER_ROOT_OVERRIDE}" && ! -x "${FLUTTER_ROOT}/bin/flutter" ]]; then
    mkdir -p "${FLUTTER_SDK_PARENT}"
    TAR_FILE="${DL_DIR}/flutter_linux_${FLUTTER_VER}-stable.tar.xz"
    if [[ ! -s "${TAR_FILE}" ]]; then
        echo "[build-flutter-amr] Downloading Flutter SDK ${FLUTTER_VER}..."
        curl -fsSL --retry 3 -o "${TAR_FILE}.tmp" "${FLUTTER_SDK_URL}"
        mv -f "${TAR_FILE}.tmp" "${TAR_FILE}"
    fi
    echo "[build-flutter-amr] Extracting Flutter SDK ${FLUTTER_VER}..."
    rm -rf "${FLUTTER_ROOT}"
    tar -xf "${TAR_FILE}" -C "${FLUTTER_SDK_PARENT}"
fi

# Ensure arm64 (and optional x64) engine/gen_snapshot artifacts are cached
"${SCRIPT_DIR}/build-compat-flutter.sh" deps --arch aarch64
if [[ "${WITH_HOST_X64}" -eq 1 ]]; then
    "${SCRIPT_DIR}/build-compat-flutter.sh" deps --arch x86_64
fi

FLUTTER_BIN="${FLUTTER_ROOT}/bin/flutter"
DART_BIN="${FLUTTER_ROOT}/bin/cache/dart-sdk/bin/dart"
DART_AOT_BIN="${FLUTTER_ROOT}/bin/cache/dart-sdk/bin/dartaotruntime"
if [[ ! -x "${DART_BIN}" ]]; then
    DART_BIN="${FLUTTER_ROOT}/bin/dart"
fi

DART_CERT_ARGS=()
if [[ -n "${SSL_CERT_FILE:-}" && -f "${SSL_CERT_FILE}" ]]; then
    DART_CERT_ARGS+=(--root-certs-file="${SSL_CERT_FILE}")
elif [[ -n "${CURL_CA_BUNDLE:-}" && -f "${CURL_CA_BUNDLE}" ]]; then
    DART_CERT_ARGS+=(--root-certs-file="${CURL_CA_BUNDLE}")
fi

DARTDEV_AOT="${FLUTTER_ROOT}/bin/cache/dart-sdk/bin/snapshots/dartdev_aot.dart.snapshot"
run_dart_pub_get() {
    local target_dir="$1"
    if [[ -f "${DARTDEV_AOT}" && -x "${DART_AOT_BIN}" ]]; then
        (cd "${target_dir}" && FLUTTER_ROOT="${FLUTTER_ROOT}" "${DART_AOT_BIN}" "${DART_CERT_ARGS[@]}" "${DARTDEV_AOT}" pub get --no-precompile)
    else
        (cd "${target_dir}" && FLUTTER_ROOT="${FLUTTER_ROOT}" "${DART_BIN}" "${DART_CERT_ARGS[@]}" pub get --no-precompile)
    fi
}

# Bootstrap flutter_tools package config over proxy TLS if missing
if [[ ! -f "${FLUTTER_ROOT}/packages/flutter_tools/.dart_tool/package_config.json" ]]; then
    run_dart_pub_get "${FLUTTER_ROOT}/packages/flutter_tools" >/dev/null
fi

# Precache desktop artifacts so patched_sdk & frontend_server snapshot exist
if [[ ! -d "${FLUTTER_ROOT}/bin/cache/artifacts/engine/common/flutter_patched_sdk_product" ]]; then
    "${FLUTTER_BIN}" --no-version-check --suppress-analytics config --no-analytics >/dev/null 2>&1 || true
    "${FLUTTER_BIN}" --no-version-check --suppress-analytics precache --linux >/dev/null
fi

PKG_NAME="$(python3 -c '
import sys
for line in open(sys.argv[1]):
    s = line.strip()
    if s.startswith("name:"):
        print(s.split(":", 1)[1].strip())
        break
' "${PROJ_DIR}/pubspec.yaml")"

APP_ID="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["appid"])' "${PROJ_DIR}/manifest.json")"
APP_NAME="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["appName"])' "${PROJ_DIR}/manifest.json")"
if [[ -z "${OUT_AMR}" ]]; then
    OUT_AMR="${PROJ_DIR}/dist/${APP_ID}.amr"
fi

BUNDLE_DEFINE_ARGS=()
FRONTEND_DEFINE_ARGS=()
for d in "${DART_DEFINES[@]+"${DART_DEFINES[@]}"}"; do
    BUNDLE_DEFINE_ARGS+=(--dart-define="${d}")
    FRONTEND_DEFINE_ARGS+=(-D"${d}")
done

echo "[build-flutter-amr] Building '${APP_NAME}' (${APP_ID}, pkg=${PKG_NAME})..."
DARTDEV_AOT="${FLUTTER_ROOT}/bin/cache/dart-sdk/bin/snapshots/dartdev_aot.dart.snapshot"
(
    cd "${PROJ_DIR}"
    if [[ -f "${DARTDEV_AOT}" && -x "${DART_AOT_BIN}" ]]; then
        FLUTTER_ROOT="${FLUTTER_ROOT}" "${DART_AOT_BIN}" "${DART_CERT_ARGS[@]}" "${DARTDEV_AOT}" pub get --no-precompile
    else
        FLUTTER_ROOT="${FLUTTER_ROOT}" "${DART_BIN}" "${DART_CERT_ARGS[@]}" pub get --no-precompile
    fi
    OPENFALCON_SKIP_CNATIVEAPI=1 "${FLUTTER_BIN}" --no-version-check --suppress-analytics build bundle --release --no-pub "${BUNDLE_DEFINE_ARGS[@]+"${BUNDLE_DEFINE_ARGS[@]}"}"
)

STAGE="$(mktemp -d)"
trap 'rm -rf "${STAGE}"' EXIT

mkdir -p "${STAGE}/of_flutter" "${STAGE}/tools"
cp -a "${PROJ_DIR}/build/flutter_assets" "${STAGE}/of_flutter/flutter_assets"
rm -f "${STAGE}/of_flutter/flutter_assets/kernel_blob.bin"
cp -f "${PROJ_DIR}/manifest.json" "${STAGE}/manifest.json"

ICON_REL="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("icon",""))' "${PROJ_DIR}/manifest.json")"
if [[ -n "${ICON_REL}" && -f "${PROJ_DIR}/${ICON_REL}" ]]; then
    mkdir -p "${STAGE}/$(dirname "${ICON_REL}")"
    cp -f "${PROJ_DIR}/${ICON_REL}" "${STAGE}/${ICON_REL}"
fi

# Locate frontend_server snapshot & flutter_patched_sdk_product
FRONTEND_SNAP=""
for cand in \
    "${FLUTTER_ROOT}/bin/cache/dart-sdk/bin/snapshots/frontend_server_aot.dart.snapshot" \
    "${FLUTTER_ROOT}/bin/cache/dart-sdk/bin/snapshots/frontend_server.dart.snapshot"; do
    if [[ -f "${cand}" ]]; then
        FRONTEND_SNAP="${cand}"
        break
    fi
done
PATCHED_SDK=""
for cand in \
    "${FLUTTER_ROOT}/bin/cache/artifacts/engine/common/flutter_patched_sdk_product" \
    "${FLUTTER_ROOT}/bin/cache/artifacts/engine/common/flutter_patched_sdk"; do
    if [[ -d "${cand}" ]]; then
        PATCHED_SDK="${cand}"
        break
    fi
done
if [[ -z "${FRONTEND_SNAP}" || -z "${PATCHED_SDK}" ]]; then
    echo "[build-flutter-amr] ERROR: Missing frontend_server snapshot or flutter_patched_sdk in ${FLUTTER_ROOT}" >&2
    exit 1
fi

echo "[build-flutter-amr] Compiling Dart AOT kernel..."
if [[ "${FRONTEND_SNAP}" == *_aot.dart.snapshot && -x "${DART_AOT_BIN}" ]]; then
    FRONTEND_RUNNER="${DART_AOT_BIN}"
else
    FRONTEND_RUNNER="${DART_BIN}"
fi
"${FRONTEND_RUNNER}" "${FRONTEND_SNAP}" \
    --sdk-root "${PATCHED_SDK}" \
    --target=flutter \
    --target-os=linux \
    --no-print-incremental-dependencies \
    -Ddart.vm.product=true \
    "${FRONTEND_DEFINE_ARGS[@]+"${FRONTEND_DEFINE_ARGS[@]}"}" \
    --aot --tfa \
    --packages "${PROJ_DIR}/.dart_tool/package_config.json" \
    --output-dill "${STAGE}/tools/app.dill" \
    "package:${PKG_NAME}/main.dart"

extract_gen_snapshot() {
    local zip_path="$1"
    local out_bin="$2"
    python3 - "${zip_path}" "${out_bin}" <<'PYEOF'
import os, sys, zipfile
zp, out_bin = sys.argv[1:3]
with zipfile.ZipFile(zp, "r") as z:
    cand = [n for n in z.namelist() if n.endswith("gen_snapshot")][0]
    with open(out_bin, "wb") as wf:
        wf.write(z.read(cand))
os.chmod(out_bin, 0o755)
PYEOF
}

echo "[build-flutter-amr] Generating ARM64 AOT ELF (libapp.so) via qemu-aarch64..."
extract_gen_snapshot "${ENG_CACHE}/linux-arm64-flutter-gtk.zip" "${STAGE}/tools/gen_snapshot_arm64"
/usr/bin/qemu-aarch64 -L "${BOOKWORM_SYSROOT}" \
    "${STAGE}/tools/gen_snapshot_arm64" \
    --deterministic \
    --snapshot_kind=app-aot-elf \
    --elf="${STAGE}/of_flutter/libapp.so" \
    --strip \
    "${STAGE}/tools/app.dill"

if [[ "${WITH_HOST_X64}" -eq 1 ]]; then
    echo "[build-flutter-amr] Generating x86_64 host AOT ELF (libapp_x64.so)..."
    HOST_GEN_SNAP=""
    for cand in \
        "${FLUTTER_ROOT}/bin/cache/artifacts/engine/linux-x64-release/gen_snapshot" \
        "${FLUTTER_ROOT}/bin/cache/artifacts/engine/linux-x64/gen_snapshot"; do
        if [[ -x "${cand}" ]]; then
            HOST_GEN_SNAP="${cand}"
            break
        fi
    done
    if [[ -z "${HOST_GEN_SNAP}" ]]; then
        echo "[build-flutter-amr] ERROR: Missing linux-x64 release gen_snapshot under ${FLUTTER_ROOT}" >&2
        exit 1
    fi
    "${HOST_GEN_SNAP}" \
        --deterministic \
        --snapshot_kind=app-aot-elf \
        --elf="${STAGE}/of_flutter/libapp_x64.so" \
        --strip \
        "${STAGE}/tools/app.dill"
fi

if [[ ${#NATIVE_LIBS[@]} -gt 0 ]]; then
    mkdir -p "${STAGE}/of_flutter/lib"
    for nl in "${NATIVE_LIBS[@]}"; do
        cp -f "${nl}" "${STAGE}/of_flutter/lib/$(basename "${nl}")"
        chmod 0755 "${STAGE}/of_flutter/lib/$(basename "${nl}")"
    done
fi

rm -rf "${STAGE}/tools"

cat > "${STAGE}/of_flutter/abi.json" <<EOF
{
  "abi": "flutter-v1",
  "flutterVersion": "${FLUTTER_VER}",
  "engineRevision": "${ENGINE_REV}",
  "frameworkRevision": "${FRAMEWORK_REV}"
}
EOF

# Generate BC_VERSION=1 stock fallback stub (app.js.bin & index.js.bin)
STUB_JS="${OF_DIR}/../openfalcon-sdk/packages/vite-plugin/dist/stub-bc-v1.js"
if [[ -f "${STUB_JS}" ]] && command -v node >/dev/null 2>&1; then
    node -e "
const fs = require('fs');
const stub = require('${STUB_JS}');
fs.writeFileSync('${STAGE}/app.js.bin', stub.encodeQuickJsV1EvalModule('app.js', stub.buildStockFallbackAppScript(${APP_NAME@Q})));
fs.writeFileSync('${STAGE}/index.js.bin', stub.encodeQuickJsV1EvalModule('index.js', stub.buildStockFallbackIndexScript()));
"
fi

mkdir -p "$(dirname "${OUT_AMR}")"
python3 - "${STAGE}" "${OUT_AMR}" <<'PYEOF'
import os, sys, zipfile
src, out = sys.argv[1:3]
with zipfile.ZipFile(out, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as z:
    for root, _, files in os.walk(src):
        for f in sorted(files):
            fp = os.path.join(root, f)
            rel = os.path.relpath(fp, src)
            z.write(fp, rel)
print(f"[build-flutter-amr] Packaged {out} ({os.path.getsize(out) / 1024:.1f} KB)")
PYEOF
