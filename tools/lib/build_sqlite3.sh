#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Shared helper to cross-compile sqlite3 shared library (FTS4/FTS5/JSON1/RTREE enabled)
# from cached sqlite3 source tarball across compat32-uclibc and compat-flutter-v1 builds.
#
# Usage:
#   source tools/lib/build_sqlite3.sh
#   build_shared_sqlite3 <tarball> <work_dir> <out_lib_dir> <out_inc_dir_or_empty> <strip_bin_or_empty> <cc> [cc_args...]

build_shared_sqlite3() {
    local tarball="$1"
    local work_dir="$2"
    local out_lib_dir="$3"
    local out_inc_dir="$4"
    local strip_bin="$5"
    local cc="$6"
    shift 6
    local cc_args=("$@")

    if [[ ! -f "${tarball}" ]]; then
        echo "[build_sqlite3] ERROR: Missing tarball ${tarball}" >&2
        return 1
    fi

    rm -rf "${work_dir}"
    mkdir -p "${work_dir}/src" "${out_lib_dir}"
    tar -xf "${tarball}" -C "${work_dir}/src"

    local sqlite_src
    sqlite_src="$(find "${work_dir}/src" -maxdepth 1 -type d -name 'sqlite*' | head -n 1)"
    if [[ -z "${sqlite_src}" ]]; then
        echo "[build_sqlite3] ERROR: Failed to locate extracted sqlite source dir in ${work_dir}/src" >&2
        return 1
    fi

    if [[ ! -f "${sqlite_src}/sqlite3.c" ]]; then
        mkdir -p "${work_dir}/gen"
        (
            cd "${work_dir}/gen"
            "${sqlite_src}/configure" --disable-tcl >/dev/null
            make -j"$(nproc)" sqlite3.c sqlite3.h >/dev/null
        )
        cp -f "${work_dir}/gen/sqlite3.c" "${work_dir}/gen/sqlite3.h" "${sqlite_src}/"
    fi

    local out_so="${out_lib_dir}/libsqlite3.so.0.8.6"
    "${cc}" "${cc_args[@]}" \
        -O2 -fPIC -shared \
        -Wl,-soname,libsqlite3.so.0 -Wl,-rpath,'$ORIGIN' \
        -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS4 -DSQLITE_ENABLE_FTS5 \
        -DSQLITE_ENABLE_JSON1 -DSQLITE_ENABLE_RTREE -DSQLITE_DEFAULT_MEMSTATUS=0 \
        "${sqlite_src}/sqlite3.c" \
        -o "${out_so}" -lpthread -ldl -lm

    if [[ -n "${strip_bin}" ]]; then
        "${strip_bin}" --strip-unneeded "${out_so}" || true
    fi
    chmod 0755 "${out_so}"
    ln -sfn libsqlite3.so.0.8.6 "${out_lib_dir}/libsqlite3.so.0"
    ln -sfn libsqlite3.so.0 "${out_lib_dir}/libsqlite3.so"

    if [[ -n "${out_inc_dir}" ]]; then
        mkdir -p "${out_inc_dir}"
        cp -f "${sqlite_src}/sqlite3.h" "${out_inc_dir}/sqlite3.h"
        if [[ -f "${sqlite_src}/src/sqlite3ext.h" ]]; then
            cp -f "${sqlite_src}/src/sqlite3ext.h" "${out_inc_dir}/sqlite3ext.h"
        elif [[ -f "${sqlite_src}/sqlite3ext.h" ]]; then
            cp -f "${sqlite_src}/sqlite3ext.h" "${out_inc_dir}/sqlite3ext.h"
        fi
    fi
}
