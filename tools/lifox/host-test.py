#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Independent host checks for mkfs format, safety, and PBKDF2."""
import argparse
import hashlib
import hmac
import json
from pathlib import Path
import struct
import subprocess
import tempfile


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--mkfs", type=Path, required=True)
    args = parser.parse_args()
    require(args.mkfs.is_file(), "missing mkfs.lifoxfs")
    results = []
    with tempfile.TemporaryDirectory(prefix="lifox-host-test-") as tmp:
        root = Path(tmp)
        existing = root / "existing.img"
        existing.write_bytes(b"DO-NOT-OVERWRITE")
        proc = subprocess.run([args.mkfs, "-s", "8", "-n", "16", existing],
                              capture_output=True, check=False)
        require(proc.returncode != 0 and existing.read_bytes() == b"DO-NOT-OVERWRITE",
                "mkfs overwrote an existing file without -f")
        results.append("existing-file-protection")

        for name, extra in (("bad-size", ["-s", "invalid"]),
                            ("small-size", ["-s", "7"]),
                            ("empty-password", ["-s", "8", "-p", ""])):
            output = root / (name + ".img")
            proc = subprocess.run([args.mkfs, *extra, "-n", "16", output],
                                  capture_output=True, check=False)
            require(proc.returncode != 0, name + " was accepted")
            results.append(name + "-rejection")

        image = root / "sealed.img"
        password = b"test-password"
        subprocess.run([args.mkfs, "-s", "8", "-n", "16", "-p",
                        password.decode(), image], check=True, capture_output=True)
        data = image.read_bytes()
        require(data[:6] == b"LFXFS1", "bad magic")
        require(struct.unpack_from("<I", data, 8)[0] == 2, "bad version")
        require(struct.unpack_from("<I", data, 60)[0] & 1, "sealed flag missing")
        salt = data[88:104]
        verifier = data[104:120]
        key = hashlib.pbkdf2_hmac("sha256", password, salt, 4096, 32)
        expected = hashlib.sha256(key).digest()[:16]
        require(hmac.compare_digest(verifier, expected),
                "mkfs KDF differs from independent hashlib.pbkdf2_hmac")
        results.append("independent-pbkdf2-sha256-4096")

        itab_start = struct.unpack_from("<Q", data, 40)[0]
        root_off = itab_start * 4096 + 256
        root_mode = struct.unpack_from("<H", data, root_off)[0]
        root_size = struct.unpack_from("<Q", data, root_off + 12)[0]
        root_nlink = struct.unpack_from("<I", data, root_off + 36)[0]
        require(root_mode == 0o040755, "root mode is not 040755")
        require(root_size == 0, "root size is not zero")
        require(root_nlink == 2, "root nlink is not two")
        results.append("root-inode-byte-layout")

    print(json.dumps({"status": "PASS", "checks": results}, indent=2))


if __name__ == "__main__":
    main()
