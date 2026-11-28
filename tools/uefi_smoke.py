#!/usr/bin/env python3
"""UEFI (OVMF) smoke test: boots the ISO through the real UEFI loader.

Builds a 4MB OVMF flash image from QEMU's edk2 parts, boots with q35,
waits for `[kernel] login ready`, optionally logs in and saves a screenshot.

Usage:
  python tools/uefi_smoke.py [--qemu PATH] [--seconds 40] [--shot out.png]

Exit code 0 on success. Requires the ISO built by build.py.
"""
import argparse
import json
import os
import socket
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def version_tag():
    try:
        return open(os.path.join(ROOT, "VERSION"), encoding="utf-8").read().strip()
    except OSError:
        return ""


def find(qemu, name):
    if qemu:
        return qemu
    p = shutil.which(name) or shutil.which(name + ".exe")
    if p:
        return p
    for p in (r"D:\QUEM\qemu\%s.exe" % name, r"C:\Program Files\qemu\%s.exe" % name):
        if os.path.exists(p):
            return p
    return None


def build_ovmf(share, out):
    vars_p = os.path.join(share, "edk2-i386-vars.fd")
    code_p = os.path.join(share, "edk2-x86_64-code.fd")
    if not (os.path.exists(vars_p) and os.path.exists(code_p)):
        return None
    v = open(vars_p, "rb").read()
    c = open(code_p, "rb").read()
    buf = bytearray(4 * 1024 * 1024)
    buf[0:len(v)] = v
    buf[len(v):len(v) + len(c)] = c
    open(out, "wb").write(buf)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qemu", default=None)
    ap.add_argument("--seconds", type=int, default=45)
    ap.add_argument("--shot", default=None)
    ap.add_argument("--login", action="store_true")
    args = ap.parse_args()
    qemu = find(args.qemu, "qemu-system-x86_64")
    if not qemu:
        print("RESULT: SKIP - qemu not found")
        return 1
    share = os.path.join(os.path.dirname(qemu), "share")
    tmp = tempfile.mkdtemp(prefix="umdos-uefi-")
    ovmf = build_ovmf(share, os.path.join(tmp, "OVMF-4MB.fd"))
    if not ovmf:
        print("RESULT: SKIP - OVMF files not found in", share)
        return 1
    tag = version_tag()
    iso = os.path.join(ROOT, "UMDos %s.iso" % tag)
    if not os.path.exists(iso):
        print("RESULT: FAIL - missing ISO:", iso)
        return 1
    ser = os.path.join(tmp, "serial.txt")
    qmp_port = 4473 + (os.getpid() % 1000)
    cmd = [qemu, "-m", "256M", "-machine", "q35", "-cpu", "qemu64", "-accel", "tcg",
           "-cdrom", iso, "-vga", "std", "-display", "none",
           "-serial", "file:" + ser, "-net", "none", "-no-reboot",
           "-qmp", "tcp:127.0.0.1:%d,server,nowait" % qmp_port,
           "-drive", "if=pflash,format=raw,file=" + ovmf]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    sock = None
    for _ in range(40):
        time.sleep(1)
        try:
            sock = socket.create_connection(("127.0.0.1", qmp_port), timeout=2)
            break
        except OSError:
            pass
    ready = False
    text = ""
    deadline = time.time() + args.seconds
    while time.time() < deadline:
        time.sleep(1)
        if os.path.exists(ser):
            text = open(ser, "rb").read().decode("latin1", "replace")
            if "[kernel] login ready" in text:
                ready = True
                break
    if args.login and sock and ready:
        sock.sendall(b'{"execute":"qmp_capabilities"}\n')
        time.sleep(0.3)

        def send(c):
            sock.sendall((json.dumps({"execute": "human-monitor-command",
                                      "arguments": {"command-line": c}}) + "\n").encode())
            time.sleep(0.3)
        for ch in "user":
            send("sendkey " + ch)
        send("sendkey tab")
        for ch in "umdos":
            send("sendkey " + ch)
        send("sendkey ret")
        time.sleep(4)
        text = open(ser, "rb").read().decode("latin1", "replace") if os.path.exists(ser) else ""
        ready = "login ok, desktop" in text
    if args.shot and sock:
        ppm = os.path.join(tmp, "shot.ppm")
        sock.sendall((json.dumps({"execute": "screendump",
                                  "arguments": {"filename": ppm.replace("\\", "/")}}) + "\n").encode())
        time.sleep(1.5)
        if os.path.exists(ppm):
            try:
                from PIL import Image
                Image.open(ppm).save(args.shot)
                print("  shot", args.shot)
            except Exception as e:
                print("  shot failed:", e)
    try:
        if sock:
            sock.sendall(b'{"execute":"quit"}\n')
        time.sleep(0.5)
    except Exception:
        pass
    p.kill()
    ok = ready and "PANIC" not in text
    print("  serial: %d bytes, login ready=%s, panic=%s" % (len(text), ready, "PANIC" in text))
    print("RESULT:", "PASS" if ok else "FAIL")
    if not ok:
        for l in [x for x in text.splitlines() if x.strip()][-6:]:
            print("   ", l[:110])
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
