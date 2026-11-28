#!/usr/bin/env python3
"""P20 acceptance in the Unicorn UI emulator.

Covers:
  - pkg install / duplicate / bad package / list / remove / errors
  - dynamic start-menu Programs fly-out reads /apps manifests
  - clicking the installed app runs the VFS-loaded ELF (emulator: load selftest)
  - screenshots of terminal install/list, Start menu, Programs, app console

Real-QEMU proof is tools/qemu_pkg_accept.py; this test is fast and keeps the
existing emulator regressions runnable without GDT/IDT support.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import emu
from emu import Machine, list_addr
from unicorn.x86_const import UC_X86_REG_RIP
from emu_ui import Kernel, UIFlow
sys.path.insert(0, emu.ROOT)
import fsgen
import mkpkg

SHOTS = os.path.join(emu.ROOT, "shots")
LONG64 = None


def check(name, cond):
    print("[%s] %s" % ("OK" if cond else "FAIL", name))
    return bool(cond)


def boot(image=None):
    m = Machine(edd=False, drive=0x00, image=image)
    m.cmos = {0x00: 0x56, 0x02: 0x34, 0x04: 0x12, 0x0A: 0x00, 0x0B: 0x02}
    m.cmos_idx = 0
    assert m.run_until(LONG64) == "ok"
    mem = bytes(m.mu.mem_read(0, 0x100000))
    k = Kernel(mem, fb_base=m.fb, w=m.xres, h=m.yres)
    k.mu.reg_write(UC_X86_REG_RIP, LONG64)
    k.run_until({0x10})
    k.run_until({0x20})
    k.settle()
    return k


def login(k):
    k.type_text("user")
    k.type_text("\t")
    k.type_text("umdos")
    k.type_text("\r")
    return k.run_until({0x30})


def run_cmd(k, text, budget=60_000_000):
    k.type_text(text)
    k.run(budget)


def dependency_image():
    """Floppy image whose FS carries HELLO.UMPKG + an addon that depends on hello."""
    hello = open(os.path.join(emu.ROOT, "packages", "hello.umpkg"), "rb").read()
    elf = open(os.path.join(emu.BIN, "hello.elf"), "rb").read()
    addon = mkpkg.build("addon", "Hello Addon", "1.0", "HELLO.ELF", "hello",
                        [("HELLO.ELF", elf)], icon_name=mkpkg.DEFAULT_ICON,
                        icon_data=mkpkg.default_icon())
    fs = fsgen.build(256 * 512, extra_files=[("HELLO.UMPKG", hello),
                                             ("ADDON.UMPKG", addon)])
    img = bytearray(open(emu.IMG, "rb").read())
    lba = 512
    img[lba * 512:lba * 512 + len(fs)] = fs
    return bytes(img)


def dependency_test():
    print("\n== dependency + multi-app test ==")
    ok = True
    k = boot(dependency_image())
    ok &= check("dep boot/login", login(k) == 0x30)
    k.fkey(10)
    k.run(2_000_000)

    before = len(k.serial)
    run_cmd(k, "pkg install addon.umpkg\r")
    ok &= check("dependency checked before install",
                "install failed: missing dependency: hello" in k.serial[before:])

    run_cmd(k, "pkg install hello.umpkg\r", 80_000_000)
    before = len(k.serial)
    run_cmd(k, "pkg install addon.umpkg\r", 80_000_000)
    tail = k.serial[before:]
    ok &= check("addon installs after dependency", "[pkg] install ok: addon" in tail)

    before = len(k.serial)
    run_cmd(k, "pkg list\r")
    tail = k.serial[before:]
    ok &= check("list shows 2 apps", "[pkg] 2 app(s)" in tail and "Hello Addon" in tail)
    k.settle()
    k.shot(os.path.join(SHOTS, "p20-deps.png"))

    run_cmd(k, "pkg remove addon\r", 80_000_000)
    run_cmd(k, "pkg remove hello\r", 80_000_000)
    ok &= check("both apps removed",
                "[pkg] remove ok: addon" in k.serial and "[pkg] remove ok: hello" in k.serial)
    ok &= check("dep run no panic", "PANIC" not in k.serial and "exc vec=" not in k.serial)
    return ok


def main():
    global LONG64
    os.makedirs(SHOTS, exist_ok=True)
    LONG64, _ = list_addr(os.path.join(emu.BIN, "head.lst"),
                          lambda s: "long64:" in s, 0x9000)
    ok = True

    k = boot()
    ok &= check("boot to desktop", login(k) == 0x30)
    k.settle()

    # ---- terminal: pkg install / list / errors ----
    k.fkey(10)
    k.run(2_000_000)
    run_cmd(k, "pkg list\r")
    ok &= check("list before install is empty", "no applications installed" in k.serial)

    run_cmd(k, "pkg install hello.umpkg\r")
    s = k.serial
    ok &= check("install parses package", "[pkg] install: name=hello version=1.0.0 files=3 bytes=" in s)
    ok &= check("install writes /apps/hello", "[pkg] install ok: hello -> /apps/hello" in s)
    ok &= check("install flush/disk line", "saved to disk" in s or "RAM only" in s)
    k.settle()
    k.shot(os.path.join(SHOTS, "p20-install.png"))

    run_cmd(k, "pkg list\r")
    s = k.serial
    ok &= check("list shows hello", "hello  v1.0.0  Hello UMPkg  [HELLO.ELF] 3 files" in s)
    ok &= check("list summary", "[pkg] 1 app(s)" in s)
    k.settle()
    k.shot(os.path.join(SHOTS, "p20-list.png"))

    run_cmd(k, "pkg install hello.umpkg\r")
    ok &= check("duplicate install rejected", "install failed: already installed: hello" in k.serial)
    run_cmd(k, "pkg install README.TXT\r")
    ok &= check("bad package rejected",
                "install failed: file too short" in k.serial or
                "install failed: bad magic" in k.serial)
    run_cmd(k, "pkg remove nosuch\r")
    ok &= check("remove missing rejected", "remove failed: nosuch not installed" in k.serial)

    before = len(k.serial)
    run_cmd(k, "pkg run hello\r", 80_000_000)
    ok &= check("pkg run command launches", "[pkg] launch: hello" in k.serial[before:])
    ok &= check("pkg run command exits", "[pkg] exit: hello code=0" in k.serial[before:])
    k.type_text(" ")             # dismiss app console
    k.run(3_000_000)
    k.settle()

    k.type_text("\x1b")          # leave terminal
    k.run(2_000_000)
    k.settle()

    # ---- start menu reads /apps and launches by click ----
    flow = UIFlow(k)
    flow.move_to(30, 584)
    flow.click()
    k.settle()
    k.shot(os.path.join(SHOTS, "p20-start-menu.png"))
    ok &= check("start menu opened", 0x30 in k.log)

    flow.move_to(80, 370)
    flow.click()
    k.settle()
    ok &= check("programs lists hello", "[pkg] start menu: hello(1.0.0)" in k.serial)
    k.shot(os.path.join(SHOTS, "p20-programs.png"))

    flow.move_to(250, 374)
    flow.click()
    k.settle()
    s = k.serial
    ok &= check("click loads ELF from /apps", "[pkg] launch: hello exec=/apps/hello/HELLO.ELF" in s)
    ok &= check("ELF loaded from VFS", "[kernel] user: loaded ELF from VFS" in s)
    ok &= check("app ran (emu load selftest)", "[pkg] exit: hello code=0" in s)
    k.shot(os.path.join(SHOTS, "p20-app.png"))

    k.type_text(" ")             # dismiss app console
    k.run(3_000_000)
    k.settle()

    # ---- remove and verify menu/list are empty again ----
    k.fkey(10)
    k.run(2_000_000)
    run_cmd(k, "pkg remove hello\r")
    ok &= check("remove ok", "[pkg] remove ok: hello" in k.serial)
    before = len(k.serial)
    run_cmd(k, "pkg list\r")
    ok &= check("list empty after remove", "no applications installed" in k.serial[before:])
    k.settle()
    k.shot(os.path.join(SHOTS, "p20-remove.png"))

    ok &= check("no panic", "PANIC" not in k.serial and "exc vec=" not in k.serial)
    ok &= dependency_test()
    print("---- serial lines ----")
    for line in k.serial.splitlines():
        if ("pkg" in line or "hello" in line or "loaded ELF" in line or
                "user selftest" in line or "selftest flags" in line):
            print(repr(line))
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
