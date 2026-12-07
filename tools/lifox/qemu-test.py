#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Reproducible QEMU runtime matrix for the Lifox kernel overlay."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

MARKER = b"LIFOX_PLAINTEXT_MARKER_7f3c9d2b8a64e510"
BSIZE = 4096
PAYLOAD = 4040
# Controlled fixture creation order: root=1, a=2, a/b=3, anchor=4.
ANCHOR_INO = 4


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def pad4(f, pad=b"\0"):
    count = (-f.tell()) & 3
    if count:
        f.write(pad * count)


def newc_entry(f, name, mode, data=b"", ino=1):
    encoded = name.encode() + b"\0"
    fields = [ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(encoded), 0]
    f.write(b"070701" + b"".join(f"{x & 0xffffffff:08x}".encode() for x in fields))
    f.write(encoded)
    pad4(f)
    f.write(data)
    pad4(f)


def make_initramfs(init, output):
    raw = output.with_suffix(".cpio")
    with raw.open("wb") as f:
        newc_entry(f, "init", 0o100755, init.read_bytes())
        newc_entry(f, "TRAILER!!!", 0, ino=2)
        pad4(f)
    with raw.open("rb") as src, gzip.GzipFile(filename=str(output), mode="wb", compresslevel=9, mtime=0) as dst:
        shutil.copyfileobj(src, dst)
    raw.unlink()


def anchor_block(image):
    with image.open("rb") as f:
        sb = f.read(BSIZE)
        require(sb[:6] == b"LFXFS1", "bad superblock magic in host fixture parser")
        require(struct.unpack_from("<I", sb, 8)[0] == 2,
                "host anchor parser requires a v2 sealed fixture")
        itab_start = struct.unpack_from("<Q", sb, 40)[0]
        f.seek(itab_start * BSIZE + ANCHOR_INO * 256)
        inode = f.read(256)
        require(len(inode) == 256, "short anchor inode")
        require(struct.unpack_from("<H", inode, 0)[0] & 0o170000 == 0o100000,
                "fixture inode 4 is not the regular anchor file")
        logical, start, count = struct.unpack_from("<QQQ", inode, 44)
        require(logical == 0 and count >= 1 and start > 0,
                "anchor does not have the expected first inline extent")
        return start


def sealed_metadata(image):
    block = anchor_block(image)
    with image.open("rb") as f:
        f.seek(block * BSIZE)
        data = f.read(BSIZE)
    return {
        "block": block,
        "nonce": data[PAYLOAD:PAYLOAD + 24],
        "tag": data[PAYLOAD + 24:PAYLOAD + 40],
        "ciphertext_hash": hashlib.sha256(data[:PAYLOAD]).hexdigest(),
    }


def run_qemu(args, image, mode, log, password=None):
    cmd = [args.qemu, "-machine", "accel=tcg", "-m", "1024", "-smp", "2",
           "-kernel", str(args.kernel), "-initrd", str(args.initrd),
           "-drive", f"file={image},format=raw,if=virtio", "-display", "none",
           "-monitor", "none", "-serial", "stdio", "-no-reboot", "-append"]
    append = f"console=ttyS0 rdinit=/init panic=-1 lifox.test={mode}"
    append += f" lifox.cipher={'lifox' if password is not None else 'none'}"
    if password is not None:
        append += f" lifox.password={password}"
    cmd.append(append)
    with log.open("wb") as out:
        try:
            proc = subprocess.run(cmd, stdout=out, stderr=subprocess.STDOUT,
                                  timeout=args.timeout, check=False)
        except subprocess.TimeoutExpired:
            raise RuntimeError(f"{mode}: QEMU timeout; see {log}")
    text = log.read_text(errors="replace")
    if proc.returncode != 0 or f"LIFOX_TEST_{mode}_PASS" not in text:
        raise RuntimeError(f"{mode}: no pass marker (qemu rc={proc.returncode}); see {log}\n{text[-4000:]}")
    for signature in ("lifox-math: standard primitive and legacy API selftest passed",
                      "lifox-math: wide address selftest passed",
                      "lifox-security: standard AEAD selftest passed",
                      "lifox: security module ready"):
        if signature not in text:
            raise RuntimeError(f"{mode}: missing selftest evidence {signature}; see {log}")
    for signature in ("Kernel panic", "BUG:", "Oops:", "general protection fault", "KASAN:"):
        if signature in text:
            raise RuntimeError(f"{mode}: kernel failure {signature}; see {log}")
    print(f"PASS {mode}: {log}")
    return {"mode": mode, "log": str(log), "qemu_rc": proc.returncode}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--kernel", type=Path, required=True)
    p.add_argument("--init", type=Path, required=True)
    p.add_argument("--mkfs", type=Path, required=True)
    p.add_argument("--work", type=Path, required=True)
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--timeout", type=int, default=240)
    args = p.parse_args()
    for path in (args.kernel, args.init, args.mkfs):
        if not path.is_file():
            p.error(f"missing {path}")
    if args.work.resolve() in (Path("/"), Path.home().resolve()):
        p.error("unsafe work directory")
    args.work.mkdir(parents=True, exist_ok=True)
    args.work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work))
    args.initrd = args.work / "test-initramfs.cpio.gz"
    make_initramfs(args.init, args.initrd)
    results = []
    plain = args.work / "plain.img"
    plain_v1 = args.work / "plain-v1.img"
    sealed = args.work / "sealed.img"
    for image in (plain, plain_v1, sealed):
        image.unlink(missing_ok=True)
    subprocess.run([args.mkfs, "-s", "64", "-n", "1024", plain], check=True)
    subprocess.run([args.mkfs, "-s", "64", "-n", "1024", plain_v1], check=True)
    with plain_v1.open("r+b") as f:
        f.seek(8)
        f.write(struct.pack("<I", 1))
    subprocess.run([args.mkfs, "-s", "64", "-n", "1024", "-p", "test-password", sealed], check=True)

    results.append(run_qemu(args, plain, "basic", args.work / "plain-basic.log"))
    results.append(run_qemu(args, plain_v1, "basic", args.work / "plain-v1-basic.log"))
    results.append(run_qemu(args, sealed, "basic", args.work / "sealed-basic.log", "test-password"))
    if MARKER in sealed.read_bytes():
        raise RuntimeError("sealed image contains plaintext anchor marker")
    first = sealed_metadata(sealed)
    results.append(run_qemu(args, sealed, "rewrite", args.work / "sealed-rewrite.log", "test-password"))
    second = sealed_metadata(sealed)
    if first["block"] != second["block"] or first["nonce"] == second["nonce"]:
        raise RuntimeError("same-block rewrite reused a nonce or moved the anchor unexpectedly")
    if first["ciphertext_hash"] == second["ciphertext_hash"] or first["tag"] == second["tag"]:
        raise RuntimeError("same-block rewrite did not change ciphertext/tag")
    if MARKER in sealed.read_bytes():
        raise RuntimeError("rewritten sealed image contains plaintext anchor marker")
    print("PASS sealed nonce/ciphertext/tag change and plaintext absence")
    first["nonce"] = first["nonce"].hex()
    second["nonce"] = second["nonce"].hex()
    first["tag"] = first["tag"].hex()
    second["tag"] = second["tag"].hex()

    tampered = args.work / "tampered.img"
    shutil.copyfile(sealed, tampered)
    block = anchor_block(tampered)
    with tampered.open("r+b") as f:
        f.seek(block * BSIZE + 100)
        value = f.read(1)
        f.seek(block * BSIZE + 100)
        f.write(bytes([value[0] ^ 1]))
        f.flush()
        os.fsync(f.fileno())
    results.append(run_qemu(args, tampered, "tamper", args.work / "sealed-tamper.log", "test-password"))
    results.append(run_qemu(args, sealed, "wrong", args.work / "sealed-wrong-password.log", "wrong-password"))

    old = args.work / "old-v1-sealed.img"
    shutil.copyfile(sealed, old)
    with old.open("r+b") as f:
        f.seek(8)
        f.write(struct.pack("<I", 1))
    results.append(run_qemu(args, old, "oldv1", args.work / "sealed-old-v1.log", "test-password"))

    truncated = args.work / "truncated.img"
    shutil.copyfile(sealed, truncated)
    with truncated.open("r+b") as f:
        f.truncate(truncated.stat().st_size - BSIZE)
        f.flush()
        os.fsync(f.fileno())
    results.append(run_qemu(args, truncated, "truncated", args.work / "sealed-truncated.log", "test-password"))

    corrupt = args.work / "corrupt-super.img"
    shutil.copyfile(sealed, corrupt)
    with corrupt.open("r+b") as f:
        f.seek(16)
        f.write(struct.pack("<Q", (1 << 64) - 1))
    results.append(run_qemu(args, corrupt, "corrupt", args.work / "sealed-corrupt-super.log", "test-password"))

    summary = {"results": results, "sealed_first": first, "sealed_second": second,
               "plaintext_marker_absent": True,
               "kernel_sha256": hashlib.sha256(args.kernel.read_bytes()).hexdigest(),
               "init_sha256": hashlib.sha256(args.init.read_bytes()).hexdigest(),
               "mkfs_sha256": hashlib.sha256(args.mkfs.read_bytes()).hexdigest()}
    (args.work / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"ALL {len(results)} QEMU RUNS PASSED; evidence: {args.work}")


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        raise SystemExit(1)
