#!/usr/bin/env python3
"""P20 real-QEMU acceptance test.

Runs a copied HDD image, logs in through the real PS/2 path, then:
  1. F10 terminal -> pkg install hello.umpkg -> pkg list (serial + screenshots)
  2. Start menu -> Programs: the app is listed from /apps/hello/APP.MANIFEST
  3. click the app: kernel loads /apps/hello/HELLO.ELF from the VFS, ring3
     program prints its resource to the package console and serial
  4. pkg remove + pkg list again

Artifacts: shots/p20-qemu-*.png and the serial log path printed at the end.
Exit code 0 = all checks pass.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_smoke as qs

SHOTS = os.path.join(qs.ROOT, "shots")


def version_tag():
    return open(os.path.join(qs.ROOT, "VERSION"), encoding="utf-8").read().strip()


def hdd_image():
    return os.path.join(qs.ROOT, "UMDos %s hdd.img" % version_tag())


KEYMAP = {" ": "spc", ".": "dot", "/": "slash", "-": "minus", "=": "equal",
          "\r": "ret", "\n": "ret"}


def type_text(qmp, text, delay=0.10):
    for ch in text:
        if ch in KEYMAP:
            qmp.sendkey(KEYMAP[ch], delay=delay)
        elif ch.isupper():
            qmp.sendkey("shift-" + ch.lower(), delay=delay)
        else:
            qmp.sendkey(ch, delay=delay)


def wait_serial(path, needles, timeout, proc=None):
    deadline = time.time() + timeout
    text = ""
    while time.time() < deadline:
        text = qs.read_serial(path)
        if all(n in text for n in needles):
            return text
        if "PANIC" in text or "exc vec=" in text:
            raise qs.SmokeError("PANIC while waiting for %r" % (needles,))
        if proc is not None and proc.poll() is not None:
            raise qs.SmokeError("QEMU exited (code %s) waiting for %r"
                                % (proc.returncode, needles))
        time.sleep(0.15)
    raise qs.SmokeError("timeout waiting for %r; serial tail:\n%s"
                        % (needles, qs.tail_lines(text, 16)))


def move_rel(qmp, dx, dy):
    while dx or dy:
        sx = max(-100, min(100, dx))
        sy = max(-100, min(100, dy))
        qmp.hmp("mouse_move %d %d" % (sx, sy))
        dx -= sx
        dy -= sy
        time.sleep(0.04)
    time.sleep(0.25)


def click(qmp):
    qmp.hmp("mouse_button 1")
    time.sleep(0.18)
    qmp.hmp("mouse_button 0")
    time.sleep(0.45)


def shot(qmp, tmp, tag, strict=True):
    ppm = os.path.join(tmp, tag + ".ppm")
    png = os.path.join(SHOTS, tag + ".png")
    info = qs.screendump_check(qmp, png, ppm)
    if strict:
        if not qs.image_non_uniform(info):
            raise qs.SmokeError("screenshot %s is (almost) single-colour" % png)
    elif info["colors"] < 4:
        raise qs.SmokeError("screenshot %s has only %d colours"
                            % (png, info["colors"]))
    print("  shot      %s" % qs.image_note(info))
    return png


def run(args):
    os.makedirs(SHOTS, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="umdos-p20-")
    serial_path = os.path.join(tmp, "serial.txt")
    img_src = args.img or hdd_image()
    if not os.path.exists(img_src):
        raise qs.SmokeError("missing HDD image %s (run build.py first)" % img_src)
    img = os.path.join(tmp, "hdd.img")
    shutil.copyfile(img_src, img)

    qemu = qs.find_qemu(args.qemu)
    if not qemu:
        raise qs.SmokeError("qemu-system-x86_64 not found")
    port = qs.free_port()
    cmd = [qemu, "-m", "512M", "-display", "none",
           "-serial", "file:" + serial_path,
           "-monitor", "none", "-no-reboot",
           "-drive", "format=raw,file=" + img + ",if=ide",
           "-qmp", "tcp:127.0.0.1:%d,server,nowait" % port]
    print("QEMU:", qemu)
    print("IMAGE:", img_src)
    print("SERIAL:", serial_path)

    p = qs.start_qemu(cmd)
    qmp = None
    ok = True
    checks = []

    def check(name, cond):
        nonlocal ok
        ok &= bool(cond)
        checks.append((name, bool(cond)))
        print("  [%s] %s" % ("OK" if cond else "FAIL", name))

    try:
        text, reason = qs.wait_for_boot(
            p, serial_path, ("[kernel] login ready", "[kernel] login ok, desktop"),
            args.boot_timeout)
        if "[kernel] login ready" not in text:
            raise qs.SmokeError("login screen not reached (%s)" % reason)
        check("boot reaches login", True)
        qmp = qs.Qmp(port)
        time.sleep(0.5)
        shot(qmp, tmp, "p20-qemu-login")

        qs.send_login_keys(qmp)
        wait_serial(serial_path, ["[kernel] login ok, desktop"], args.login_wait, p)
        check("login as user", True)
        time.sleep(0.8)
        shot(qmp, tmp, "p20-qemu-desktop")

        # ---- terminal: install / list ----
        qmp.sendkey("f10", delay=0.4)
        wait_serial(serial_path, ["UMDos Terminal. Type 'help'"], 8, p)
        check("F10 terminal opens", True)

        type_text(qmp, "pkg install hello.umpkg\r")
        wait_serial(serial_path, ["[pkg] install ok: hello -> /apps/hello"], 20, p)
        time.sleep(0.4)
        shot(qmp, tmp, "p20-qemu-install", strict=False)

        type_text(qmp, "pkg list\r")
        wait_serial(serial_path, ["hello  v1.0.0  Hello UMPkg"], 10, p)
        time.sleep(0.4)
        shot(qmp, tmp, "p20-qemu-list", strict=False)

        type_text(qmp, "pkg install hello.umpkg\r")
        wait_serial(serial_path, ["install failed: already installed"], 10, p)
        type_text(qmp, "pkg install readme.txt\r")
        wait_serial(serial_path, ["install failed: file too short"], 10, p)
        check("duplicate + bad package errors", True)

        qmp.sendkey("esc", delay=0.4)
        time.sleep(0.8)

        # ---- start menu: dynamic Programs list ----
        move_rel(qmp, 30 - 400, 584 - 300)          # cursor starts at 400,300
        click(qmp)
        shot(qmp, tmp, "p20-qemu-start-menu")
        time.sleep(0.3)

        move_rel(qmp, 80 - 30, 370 - 584)
        click(qmp)
        wait_serial(serial_path, ["[pkg] start menu: hello(1.0.0)"], 8, p)
        check("start menu reads /apps manifest", True)
        time.sleep(0.3)
        shot(qmp, tmp, "p20-qemu-programs")

        move_rel(qmp, 250 - 80, 374 - 370)
        click(qmp)
        wait_serial(serial_path, ["[pkg] exit: hello code=0"], 15, p)
        text = qs.read_serial(serial_path)
        check("click launches /apps/hello/HELLO.ELF",
              "[pkg] launch: hello exec=/apps/hello/HELLO.ELF" in text)
        check("kernel loads ELF from VFS", "[kernel] user: loaded ELF from VFS" in text)
        check("ring3 app prints startup", "hello-pkg: started from .umpkg" in text)
        check("app reads package resource",
              "hello-pkg: resource README.TXT: Welcome to UMDos application packages." in text)
        time.sleep(0.5)
        shot(qmp, tmp, "p20-qemu-app", strict=False)

        qmp.sendkey("spc", delay=0.4)               # dismiss app console
        time.sleep(0.8)
        shot(qmp, tmp, "p20-qemu-back-desktop")

        # ---- remove / list ----
        qmp.sendkey("f10", delay=0.4)
        time.sleep(0.5)
        type_text(qmp, "pkg remove hello\r")
        wait_serial(serial_path, ["[pkg] remove ok: hello"], 15, p)
        type_text(qmp, "pkg list\r")
        wait_serial(serial_path, ["[pkg] no applications installed"], 10, p)
        check("remove + empty list", True)
        time.sleep(0.4)
        shot(qmp, tmp, "p20-qemu-remove", strict=False)

        text = qs.read_serial(serial_path)
        check("no panic / exception", "PANIC" not in text and "exc vec=" not in text)
        print("\n  serial markers:")
        for line in text.splitlines():
            if line.startswith("[pkg]") or "hello-pkg:" in line or "loaded ELF from VFS" in line:
                print("    " + line.strip()[:150])
    finally:
        qs.stop_qemu(p, qmp)
        if os.path.exists(serial_path):
            keep = os.path.join(SHOTS, "p20-qemu-serial.txt")
            shutil.copyfile(serial_path, keep)
            print("  serial    %s" % keep)
        if not args.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)

    print("\n  checks: %d/%d" % (sum(1 for _, c in checks if c), len(checks)))
    print("  RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description="P20 real-QEMU acceptance")
    ap.add_argument("--qemu", help="qemu-system-x86_64 path")
    ap.add_argument("--img", help="HDD image to copy (defaults to built hdd.img)")
    ap.add_argument("--boot-timeout", type=float, default=25)
    ap.add_argument("--login-wait", type=float, default=15)
    ap.add_argument("--keep-temp", action="store_true")
    args = ap.parse_args()
    try:
        return run(args)
    except qs.SmokeError as e:
        print("P20 QEMU acceptance FAILED:", e)
        return 1


if __name__ == "__main__":
    sys.exit(main())
