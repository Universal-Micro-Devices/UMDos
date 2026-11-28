#!/usr/bin/env python3
"""P19 真 QEMU 证据：登录界面、Start->About、F10 终端 cat /proc/*。

产物（shots/）：
  p19-qemu-login.png           登录界面（底部版本）
  p19-qemu-about.png           桌面 Start->About UMDos 模态对话框
  p19-qemu-terminal.png        F10 终端
  p19-qemu-proc-version.png    cat /proc/version
  p19-qemu-proc-cpuinfo.png    cat /proc/cpuinfo
  p19-qemu-proc-meminfo.png    cat /proc/meminfo
  p19-qemu-proc-uptime.png     cat /proc/uptime
  p19-qemu-proc-ps.png         cat /proc/ps
  shots/p19-qemu-serial.log    完整串口日志
  shots/p19-evidence.txt       摘要与断言

用法：python tools/p19_evidence.py
"""
import json
import os
import re
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import qemu_smoke as qs  # noqa: E402

SHOTS = os.path.join(ROOT, "shots")
VERSION = open(os.path.join(ROOT, "VERSION"), encoding="utf-8").read().strip()
LOGIN_KEYS = ["u", "s", "e", "r", "tab", "u", "m", "d", "o", "s", "ret"]
KEYMAP = {" ": "spc", "/": "slash", ".": "dot", "-": "minus",
          "_": "shift-minus", "\\": "backslash"}

os.makedirs(SHOTS, exist_ok=True)


class EvidenceError(RuntimeError):
    pass


def read_serial(path):
    return qs.read_serial(path)


def wait_text(proc, serial_path, needles, timeout):
    deadline = time.time() + timeout
    text = ""
    fatal = ("no linear framebuffer", "PANIC", "exc vec=", "disk read error",
             "A20: enable failed")
    while time.time() < deadline:
        if proc.poll() is not None:
            raise EvidenceError("QEMU exited early (code %s)" % proc.returncode)
        text = read_serial(serial_path)
        if all(n in text for n in needles):
            return text
        hit = [f for f in fatal if f in text]
        if hit:
            raise EvidenceError("fatal boot marker: %s" % hit[0])
        time.sleep(0.1)
    raise EvidenceError("timeout waiting for %r; serial tail=%r" % (needles, text[-500:]))


def shot(qmp, tag, tmp):
    ppm = os.path.join(tmp, tag + ".ppm")
    png = os.path.join(SHOTS, tag + ".png")
    qmp.screendump(ppm)
    w, h, pixels = qs.read_ppm(ppm)
    qs.save_png(png, w, h, pixels)
    print("  [SHOT] %-30s %dx%d %s" % (tag + ".png", w, h, png))
    return w, h, png


class Mouse:
    def __init__(self, w, h):
        self.x = w // 2
        self.y = h // 2

    def move_to(self, qmp, x, y, chunk=80):
        dx, dy = x - self.x, y - self.y
        while dx or dy:
            sx = max(-chunk, min(chunk, dx))
            sy = max(-chunk, min(chunk, dy))
            qmp.hmp("mouse_move %d %d" % (sx, sy))
            time.sleep(0.035)
            dx -= sx
            dy -= sy
        self.x, self.y = x, y
        time.sleep(0.15)
        print("  [MOUSE] -> (%d,%d)" % (x, y))

    def click(self, qmp):
        qmp.hmp("mouse_button 1")
        time.sleep(0.12)
        qmp.hmp("mouse_button 0")
        time.sleep(0.45)


def sendkeys(qmp, keys):
    for k in keys:
        qmp.sendkey(k, delay=0.12)


def type_line(qmp, text, wait_for, serial_path, proc, timeout=6.0):
    print("  [TYPE] %s" % text)
    for ch in text:
        qmp.sendkey(KEYMAP.get(ch, ch), delay=0.07)
    qmp.sendkey("ret", delay=0.2)
    deadline = time.time() + timeout
    while time.time() < deadline:
        text_now = read_serial(serial_path)
        if wait_for in text_now:
            return text_now
        time.sleep(0.1)
    raise EvidenceError("timeout waiting for output %r after %r; serial tail=%r"
                        % (wait_for, text, read_serial(serial_path)[-600:]))


def extract(text, start, end=None):
    i = text.find(start)
    if i < 0:
        return ""
    if end is None:
        return text[i:]
    j = text.find(end, i + len(start))
    return text[i:j if j >= 0 else None]


def main():
    qemu = qs.find_qemu(None)
    if not qemu:
        print("RESULT: FAIL - qemu not found")
        return 1
    tmp = os.path.join(SHOTS, "_p19_tmp")
    os.makedirs(tmp, exist_ok=True)
    img = os.path.join(ROOT, "UMDos %s floppy.img" % VERSION)
    p = None
    qmp = None
    evidence = []
    try:
        print("QEMU:  " + qemu)
        print("IMG:   " + os.path.basename(img))
        serial_path = ""
        text = ""
        boot_ok = False
        for attempt in range(1, 9):
            if p is not None:
                qs.stop_qemu(p)
                p = None
            serial_path = os.path.join(tmp, "serial-%d.log" % attempt)
            if os.path.exists(serial_path):
                os.remove(serial_path)
            qmp_port = qs.free_port()
            cmd = qs.base_cmd(qemu, serial_path, qmp_port) + [
                "-drive", "format=raw,file=%s,if=floppy" % img, "-boot", "a"]
            p = qs.start_qemu(cmd)
            try:
                text = wait_text(p, serial_path, ("[kernel] login ready",), 30)
                boot_ok = True
                break
            except EvidenceError as e:
                print("  [RETRY] boot %d/8: %s" % (attempt, e))
                time.sleep(1.5)
        if not boot_ok:
            raise EvidenceError("login screen not reached after 8 QEMU attempts")
        boot_current = extract(text, "[kernel] UMDos ", "\n")
        if VERSION not in boot_current:
            raise EvidenceError("boot log lacks %s: %r" % (VERSION, boot_current))
        evidence.append(("boot", boot_current))

        qmp = qs.Qmp(qmp_port)
        time.sleep(0.5)
        w, h, login_png = shot(qmp, "p19-qemu-login", tmp)
        evidence.append(("login", "shots/" + os.path.basename(login_png)))

        sendkeys(qmp, LOGIN_KEYS)
        text = wait_text(p, serial_path, ("[kernel] login ok, desktop",), 15)
        print("  [OK] login -> desktop")
        time.sleep(0.8)
        shot(qmp, "p19-qemu-desktop", tmp)

        # ---- Start -> Programs -> About UMDos ----
        mouse = Mouse(w, h)
        mouse.move_to(qmp, 30, h - 15)
        mouse.click(qmp)
        shot(qmp, "p19-qemu-startmenu", tmp)
        mouse.move_to(qmp, 30, h - 227)          # Programs row (my+4+11)
        mouse.click(qmp)
        shot(qmp, "p19-qemu-programs", tmp)
        mouse.move_to(qmp, 250, h - 135)         # About UMDos row (sy+4+4*22+11)
        mouse.click(qmp)
        time.sleep(0.4)
        about_ppm = os.path.join(tmp, "p19-qemu-about.ppm")
        qmp.screendump(about_ppm)
        aw, ah, apix = qs.read_ppm(about_ppm)
        qs.save_png(os.path.join(SHOTS, "p19-qemu-about.png"), aw, ah, apix)
        print("  [SHOT] p19-qemu-about.png %dx%d" % (aw, ah))
        evidence.append(("about", "shots/p19-qemu-about.png"))

        # 关闭 About（点击任意位置）
        mouse.move_to(qmp, w // 2, h // 2)
        mouse.click(qmp)
        time.sleep(0.3)

        # ---- F10 终端 ----
        qmp.sendkey("f10", delay=0.4)
        time.sleep(0.6)
        shot(qmp, "p19-qemu-terminal", tmp)

        type_line(qmp, "cat /proc/version", "version: " + VERSION, serial_path, p)
        time.sleep(0.3)
        shot(qmp, "p19-qemu-proc-version", tmp)
        version_out = extract(read_serial(serial_path), "cat /proc/version", "PS ")
        evidence.append(("proc_version", version_out.strip()))

        type_line(qmp, "cat /proc/cpuinfo", "vendor_id", serial_path, p)
        time.sleep(0.3)
        shot(qmp, "p19-qemu-proc-cpuinfo", tmp)
        cpu_out = extract(read_serial(serial_path), "cat /proc/cpuinfo", "PS ")
        evidence.append(("proc_cpuinfo", cpu_out.strip()))

        type_line(qmp, "cat /proc/meminfo", "frames_total", serial_path, p)
        time.sleep(0.3)
        shot(qmp, "p19-qemu-proc-meminfo", tmp)
        mem_out = extract(read_serial(serial_path), "cat /proc/meminfo", "PS ")
        evidence.append(("proc_meminfo", mem_out.strip()))

        type_line(qmp, "cat /proc/uptime", " 0.00", serial_path, p)
        time.sleep(0.3)
        shot(qmp, "p19-qemu-proc-uptime", tmp)
        up_out = extract(read_serial(serial_path), "cat /proc/uptime", "PS ")
        evidence.append(("proc_uptime", up_out.strip()))

        type_line(qmp, "cat /proc/ps", "PID  PPID STATE", serial_path, p)
        time.sleep(0.3)
        shot(qmp, "p19-qemu-proc-ps", tmp)
        ps_out = extract(read_serial(serial_path), "cat /proc/ps", "PS ")
        evidence.append(("proc_ps", ps_out.strip()))

        type_line(qmp, "ls /proc", "cpuinfo", serial_path, p)
        time.sleep(0.3)
        shot(qmp, "p19-qemu-ls-proc", tmp)
        ls_out = extract(read_serial(serial_path), "ls /proc", "PS ")
        evidence.append(("ls_proc", ls_out.strip()))

        full = read_serial(serial_path)
        with open(os.path.join(SHOTS, "p19-qemu-serial.log"), "w",
                  encoding="utf-8", newline="\n") as f:
            f.write(full)

        # ---- 断言 ----
        ev = dict(evidence)
        checks = []
        boot_line = ev.get("boot", "")
        checks.append(("boot log version", VERSION in boot_line, boot_line))
        checks.append(("login screenshot", os.path.getsize(os.path.join(
            SHOTS, "p19-qemu-login.png")) > 1000, "shots/p19-qemu-login.png"))
        checks.append(("about screenshot", os.path.getsize(os.path.join(
            SHOTS, "p19-qemu-about.png")) > 1000, "shots/p19-qemu-about.png"))
        pv = ev.get("proc_version", "")
        checks.append(("/proc/version output", VERSION in pv and "version:" in pv,
                       [ln for ln in pv.splitlines() if ln.startswith("UMDos ")] or ""))
        checks.append(("cpuinfo", "vendor_id" in ev.get("proc_cpuinfo", "") and
                       "model name" in ev.get("proc_cpuinfo", ""), ""))
        checks.append(("meminfo", "MemTotal" in ev.get("proc_meminfo", "") and
                       "frames_total" in ev.get("proc_meminfo", ""), ""))
        checks.append(("uptime", re.search(r"\d+\.\d\d 0\.00",
                       ev.get("proc_uptime", "")) is not None, ""))
        checks.append(("ps", "PID  PPID STATE" in ev.get("proc_ps", "") and
                       "kernel" in ev.get("proc_ps", ""), ""))
        checks.append(("ls /proc list", all(n in ev.get("ls_proc", "") for n in
                       ("cpuinfo", "meminfo", "uptime", "version", "ps")), ""))

        lines = ["P19 real-QEMU evidence", "VERSION: " + VERSION, ""]
        for name, ok, detail in checks:
            if isinstance(detail, list):
                detail = ", ".join(detail)
            lines.append("[%s] %s%s" % ("PASS" if ok else "FAIL", name,
                                        (": " + detail) if detail else ""))
        lines.append("")
        for key, val in evidence:
            if key in ("login", "about"):
                lines.append("%s: %s" % (key, val))
            else:
                lines.append("%s:\n%s" % (key, val))
                lines.append("")
        with open(os.path.join(SHOTS, "p19-evidence.txt"), "w",
                  encoding="utf-8", newline="\n") as f:
            f.write("\n".join(lines) + "\n")
        print("\n".join(lines))
        ok = all(c[1] for c in checks)
        print("\nRESULT: " + ("PASS" if ok else "FAIL"))
        return 0 if ok else 1
    except Exception as e:
        print("[FAIL] %s: %s" % (type(e).__name__, e))
        try:
            tail = read_serial(serial_path)[-1200:]
            print("serial tail:\n" + tail)
        except Exception:
            pass
        print("\nRESULT: FAIL")
        return 1
    finally:
        qs.stop_qemu(p, qmp)


if __name__ == "__main__":
    sys.exit(main())
