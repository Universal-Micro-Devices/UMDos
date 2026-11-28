#!/usr/bin/env python3
"""UHCI + HID boot 键盘/鼠标的真机 QEMU 验证（USB 1.1，不是 xHCI）。

QEMU 10.2 的 pc 机器默认 usb=off（不加 -usb 时 -device usb-kbd 会报
"No 'usb-bus' bus found"）；-usb 打开的是 PIIX3 自带 UHCI（8086:7020），
和题目要求的默认 UHCI 一致，不是 qemu-xhci。

验证链路：
  1. 串口出现 [usb] hid keyboard ready / [usb] hid mouse ready
  2. 登录页截图；用 QMP sendkey 打 "user"（QEMU 把 USB HID 键盘激活为首个
     handler，串口会打印 [usb] kbd report，证明按键确实走了 USB）
  3. QMP input-send-event rel (+120,+45) 移动 USB 鼠标，截图并做像素 diff；
     串口打印 [usb] mouse report: 00 78 2D 00
  4. QMP 左键按下/松开，密码框获得焦点（截图边框变蓝）
  5. USB 键盘输入 "umdos" + Enter -> [kernel] login ok, desktop
  6. 桌面截图
"""
import json
import os
import socket
import subprocess
import sys
import time

from PIL import Image, ImageChops

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
QEMU = r"D:\QUEM\qemu\qemu-system-x86_64.exe"
VERSION = open(os.path.join(ROOT, "VERSION"), encoding="utf-8").read().strip()
IMG = os.path.join(ROOT, "UMDos %s floppy.img" % VERSION)
SHOTS = os.path.join(ROOT, "shots")
SER = os.path.join(ROOT, "_usb_uhci_serial.txt")
os.makedirs(SHOTS, exist_ok=True)


def log(msg):
    print(msg, flush=True)


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


def read_serial():
    try:
        return open(SER, "rb").read().decode("latin1", "replace")
    except OSError:
        return ""


def wait_marker(markers, timeout=30.0):
    t0 = time.time()
    text = ""
    while time.time() - t0 < timeout:
        text = read_serial()
        if all(m in text for m in markers):
            return text
        if "PANIC" in text or "exc vec=" in text:
            raise RuntimeError("guest crash:\n" + "\n".join(text.splitlines()[-20:]))
        time.sleep(0.15)
    raise RuntimeError("timeout waiting %r; serial tail:\n%s" %
                       (markers, "\n".join(text.splitlines()[-20:])))


class Qmp:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.f = self.s.makefile("rwb", buffering=0)
        self.f.readline()                       # greeting
        self.cmd({"execute": "qmp_capabilities"})

    def cmd(self, obj):
        payload = (json.dumps(obj) + "\n").encode()
        self.f.write(payload)
        self.f.flush()
        time.sleep(0.05)                 # 让 QMP 处理完上一条再发下一条
        while True:
            line = self.f.readline()
            if not line:
                raise RuntimeError("QMP closed")
            r = json.loads(line)
            if "return" in r or "error" in r:
                if "error" in r:
                    raise RuntimeError("QMP error: %r" % (r,))
                return r["return"]

    def hmp(self, command):
        return self.cmd({"execute": "human-monitor-command",
                         "arguments": {"command-line": command}})

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def shot(qmp, name):
    ppm = os.path.join(SHOTS, "_%s.ppm" % name)
    qmp.cmd({"execute": "screendump", "arguments": {"filename": ppm.replace("\\", "/")}})
    time.sleep(0.45)
    im = Image.open(ppm).convert("RGB")
    im.save(os.path.join(SHOTS, "%s.png" % name))
    os.remove(ppm)
    return im


def main():
    try:
        os.remove(SER)
    except OSError:
        pass
    port = free_port()
    cmd = [QEMU, "-m", "512M",
           "-drive", "format=raw,file=%s,if=floppy" % IMG, "-boot", "a",
           "-usb", "-device", "usb-kbd", "-device", "usb-mouse",
           "-display", "none", "-serial", "file:" + SER,
           "-monitor", "none", "-no-reboot",
           "-qmp", "tcp:127.0.0.1:%d,server,nowait" % port]
    log("QEMU: " + " ".join(cmd))
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    qmp = None
    try:
        text = wait_marker(["[usb] hid keyboard ready",
                            "[usb] hid mouse ready",
                            "[kernel] login ready"], 30.0)
        log("boot: keyboard/mouse ready, login screen up")

        qmp = Qmp(port)
        mice = qmp.hmp("info mice")
        log("info mice: " + mice.replace("\r\n", " | ").strip())
        if "QEMU HID Mouse" not in mice or "* Mouse" not in mice:
            raise RuntimeError("USB HID mouse is not the current mouse handler")

        before = shot(qmp, "usb-login-before")

        # 1) USB 键盘输入用户名
        for k in ["u", "s", "e", "r"]:
            qmp.hmp("sendkey " + k)
            time.sleep(0.22)
        time.sleep(0.5)

        # 2) USB 鼠标移动到密码框（登录页光标初始在 400,300）
        qmp.cmd({"execute": "input-send-event", "arguments": {"events": [
            {"type": "rel", "data": {"axis": "x", "value": 120}},
            {"type": "rel", "data": {"axis": "y", "value": 45}},
        ]}})
        time.sleep(0.8)
        after_move = shot(qmp, "usb-login-after-mouse")
        diff = ImageChops.difference(before, after_move)
        bbox = diff.getbbox()
        log("mouse move screenshot diff bbox: %r" % (bbox,))
        if not bbox:
            raise RuntimeError("screenshot did not change after USB mouse movement")

        # 3) 左键点击密码框
        qmp.cmd({"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"button": "left", "down": True}}]}})
        time.sleep(0.2)
        qmp.cmd({"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"button": "left", "down": False}}]}})
        time.sleep(0.6)
        shot(qmp, "usb-login-after-click")

        # 4) USB 键盘输入密码并回车
        for k in ["u", "m", "d", "o", "s", "ret"]:
            qmp.hmp("sendkey " + k)
            time.sleep(0.22)

        text = wait_marker(["[kernel] login ok, desktop"], 12.0)
        shot(qmp, "usb-desktop")

        need = [
            "[usb] uhci pci=8086:7020",
            "[usb] hid keyboard ready addr=",
            "[usb] hid mouse ready addr=",
            "[usb] kbd report: 00 00 18 00 00 00 00 00",   # 'u'
            "[usb] kbd report: 00 00 28 00 00 00 00 00",   # Enter
            "[usb] mouse report: 00 78 2D 00",             # +120,+45
            "[kernel] login ok, desktop",
        ]
        missing = [m for m in need if m not in text]
        open(os.path.join(SHOTS, "usb-serial.log"), "w", encoding="utf-8",
             newline="\n").write(text)
        if missing:
            raise RuntimeError("missing serial evidence: %r" % (missing,))
        if "INFO: task hung" in text:
            raise RuntimeError("guest task hang")

        log("serial evidence: all markers present")
        for m in need:
            log("  OK  " + m)
        log("PASS: USB keyboard + mouse login -> desktop")
        return 0
    except Exception as e:
        log("FAIL: %s" % e)
        tail = "\n".join(read_serial().splitlines()[-30:])
        log("serial tail:\n" + tail)
        return 1
    finally:
        if qmp:
            try:
                qmp.cmd({"execute": "quit"})
            except Exception:
                pass
            qmp.close()
        try:
            p.wait(timeout=3)
        except Exception:
            p.kill()


if __name__ == "__main__":
    sys.exit(main())
