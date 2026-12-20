#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Shared ELF DT_NEEDED closure & symlink safety verifier for OpenFalcon packs."""

import argparse
import os
import subprocess
import sys

HOST_SYSTEM_ALLOWED = {
    "linux-vdso.so.1",
    "ld-linux-x86-64.so.2",
    "libc.so.6",
    "libm.so.6",
    "libdl.so.2",
    "libpthread.so.0",
    "librt.so.1",
    "libstdc++.so.6",
    "libgcc_s.so.1",
    "libfontconfig.so.1",
}


def verify_closure(pack_dir: str, bin_name: str, readelf_bin: str, label: str,
                   arch: str = "", allow_host_system: bool = False) -> None:
    lib_dir = os.path.join(pack_dir, "lib")
    bin_path = os.path.join(pack_dir, "bin", bin_name)

    if not os.path.isfile(bin_path):
        raise RuntimeError(f"Missing {bin_path}")
    if not os.path.isdir(lib_dir):
        raise RuntimeError(f"Missing {lib_dir}")

    avail = set(os.listdir(lib_dir))
    targets = [bin_path]
    for name in sorted(avail):
        fp = os.path.join(lib_dir, name)
        if os.path.islink(fp):
            target = os.readlink(fp)
            if os.path.isabs(target) or ".." in target.split("/"):
                raise RuntimeError(f"Non-local symlink in {label} pack: {name} -> {target}")
            if not os.path.exists(fp):
                raise RuntimeError(f"Broken symlink in {label} pack: {name} -> {target}")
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
                if dep in avail:
                    continue
                if allow_host_system and arch == "x86_64" and dep in HOST_SYSTEM_ALLOWED:
                    continue
                missing.append((os.path.relpath(fp, pack_dir), dep))

    if missing:
        suffix = f" ({arch})" if arch else ""
        raise RuntimeError(f"Unresolved DT_NEEDED in {label} pack{suffix}: {missing}")

    extra = f", arch={arch}" if arch else ""
    print(f"[{label}] Verified ELF DT_NEEDED closure across {len(targets)} binaries ({len(avail)} lib entries{extra}).")


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify ELF DT_NEEDED closure for an OpenFalcon addon/compat pack.")
    ap.add_argument("--pack-dir", required=True)
    ap.add_argument("--bin-name", required=True)
    ap.add_argument("--readelf", required=True)
    ap.add_argument("--label", default="pack")
    ap.add_argument("--arch", default="")
    ap.add_argument("--allow-host-system", action="store_true")
    args = ap.parse_args()
    verify_closure(args.pack_dir, args.bin_name, args.readelf, args.label, args.arch, args.allow_host_system)
    return 0


if __name__ == "__main__":
    sys.exit(main())
