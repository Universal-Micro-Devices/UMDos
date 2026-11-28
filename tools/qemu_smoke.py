#!/usr/bin/env python3
"""Real-QEMU smoke test for UMDos (required for every version since dev.16).

Serial smoke (always):
  - floppy / HDD / ISO images boot with the real QEMU binary
  - serial log reaches ``[kernel] login ready`` (or the desktop)
  - no ``PANIC`` / ``exc vec=``

Interactive login (``--interactive``, floppy by default):
  - QEMU is started with a QMP socket
  - after ``[kernel] login ready`` the keys ``user<TAB>umdos<ENTER>`` are sent
    with HMP ``sendkey`` through QMP ``human-monitor-command``
  - the serial log must show ``[kernel] login ok, desktop``
  - a screendump is written to ``shots/qemu-smoke-desktop.png`` and must be
    non-uniform (many distinct colours + luminance variance)

Installer ISO smoke (``--installer``, optional and non-fatal):
  - the installer has no serial output, so the 0xE9 debug console is captured
    with ``-debugcon``; the welcome marker is 0x40
  - a screendump to ``shots/qemu-smoke-installer.png`` must be non-uniform
  - a failure only warns

Usage:
  python tools/qemu_smoke.py
  python tools/qemu_smoke.py --interactive --installer
  python tools/qemu_smoke.py --interactive --all-interactive
  python tools/qemu_smoke.py --interactive --workaround-if0   # test-only

Exit code 0 = all enabled mandatory checks pass.  Installer warnings do not
change the exit code.
"""
import argparse
import glob
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHOTS = os.path.join(ROOT, "shots")
LOGIN_KEYS = ["u", "s", "e", "r", "tab", "u", "m", "d", "o", "s", "ret"]
LOGIN_USER = "user"
LOGIN_PASS = "umdos"


class SmokeError(RuntimeError):
    pass


def log(msg=""):
    print(msg, flush=True)


def fmt_seconds(value):
    return "%.1fs" % value


def version_tag():
    try:
        with open(os.path.join(ROOT, "VERSION"), encoding="utf-8") as f:
            return f.read().strip()
    except OSError:
        return ""


def find_qemu(explicit):
    if explicit:
        return explicit
    for name in ("qemu-system-x86_64", "qemu-system-x86_64.exe"):
        p = shutil.which(name)
        if p:
            return p
    for p in (r"D:\QUEM\qemu\qemu-system-x86_64.exe",
              r"C:\Program Files\qemu\qemu-system-x86_64.exe"):
        if os.path.exists(p):
            return p
    return None


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


def read_bytes(path):
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError:
        return b""


def read_serial(path):
    return read_bytes(path).decode("latin1", "replace")


def tail_lines(text, limit=12):
    lines = [line.rstrip() for line in text.splitlines() if line.strip()]
    return lines[-limit:]


def print_tail(text, limit=12, indent="      "):
    lines = tail_lines(text, limit)
    if not lines:
        log(indent + "(serial log is empty)")
        return
    log(indent + "serial tail:")
    for line in lines:
        log(indent + "  " + line[:140])


def base_cmd(qemu, serial_path, qmp_port=None, gdb_port=None):
    cmd = [qemu, "-m", "512M", "-display", "none",
           "-serial", "file:" + serial_path,
           "-monitor", "none", "-no-reboot"]
    if qmp_port:
        cmd += ["-qmp", "tcp:127.0.0.1:%d,server,nowait" % qmp_port]
    if gdb_port:
        cmd += ["-gdb", "tcp:127.0.0.1:%d,server,nowait" % gdb_port]
    return cmd


def start_qemu(cmd):
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.35)
    if p.poll() is not None:
        raise SmokeError("QEMU exited immediately (code %s)" % p.returncode)
    return p


def stop_qemu(p, qmp=None, gdb=None):
    if qmp is not None:
        try:
            qmp.quit()
        except Exception:
            pass
        try:
            qmp.close()
        except Exception:
            pass
    if gdb is not None:
        try:
            gdb.close()
        except Exception:
            pass
    if p is None:
        return
    try:
        p.wait(timeout=3)
    except Exception:
        try:
            p.kill()
        except Exception:
            pass
        try:
            p.wait(timeout=3)
        except Exception:
            pass


class Qmp:
    """Minimal QMP client (JSON lines)."""

    def __init__(self, port, timeout=6.0):
        self.sock = None
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
                break
            except OSError:
                time.sleep(0.1)
        if self.sock is None:
            raise SmokeError("cannot connect to QMP port %d" % port)
        self.sock.settimeout(timeout)
        self.f = self.sock.makefile("rwb")
        greeting = self.f.readline()
        if not greeting:
            raise SmokeError("QMP closed before greeting")
        self.next_id = 0
        self.cmd("qmp_capabilities", timeout=timeout)

    def cmd(self, execute, arguments=None, timeout=6.0):
        self.next_id += 1
        mid = self.next_id
        msg = {"execute": execute, "id": mid}
        if arguments is not None:
            msg["arguments"] = arguments
        try:
            self.sock.settimeout(timeout)
            self.f.write((json.dumps(msg) + "\n").encode("utf-8"))
            self.f.flush()
        except OSError as e:
            raise SmokeError("QMP write failed: %s" % e)
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                self.sock.settimeout(max(0.1, deadline - time.time()))
                line = self.f.readline()
            except socket.timeout:
                break
            except OSError as e:
                raise SmokeError("QMP read failed: %s" % e)
            if not line:
                raise SmokeError("QMP connection closed")
            try:
                obj = json.loads(line.decode("utf-8", "replace"))
            except ValueError:
                continue
            if "event" in obj:
                continue
            if obj.get("id") != mid:
                continue
            if "error" in obj:
                err = obj["error"]
                raise SmokeError("QMP %s failed: %s" % (execute, err.get("desc", err)))
            return obj
        raise SmokeError("QMP command timed out: %s" % execute)

    def hmp(self, command):
        obj = self.cmd("human-monitor-command", {"command-line": command})
        return obj.get("return", "")

    def sendkey(self, key, delay=0.12):
        self.hmp("sendkey " + key)
        time.sleep(delay)

    def screendump(self, path):
        self.cmd("screendump", {"filename": path})

    def quit(self):
        try:
            self.cmd("quit", timeout=2.0)
        except Exception:
            pass

    def close(self):
        try:
            self.f.close()
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass


class GdbRsp:
    """Minimal GDB remote-serial-protocol client, used only by --workaround-if0.

    The workaround is a *test harness* aid: it clears the kernel's global
    ``irq_seen`` so the existing polling fallback in input_poll() consumes the
    real PS/2 scancodes.  It does not modify the kernel image or source.
    """

    def __init__(self, port, timeout=6.0):
        self.sock = None
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
                break
            except OSError:
                time.sleep(0.1)
        if self.sock is None:
            raise SmokeError("cannot connect to GDB port %d" % port)
        self.sock.settimeout(timeout)
        self.buf = bytearray()
        stop = self.cmd("?")
        if not stop or not (stop.startswith("S") or stop.startswith("T")):
            raise SmokeError("unexpected GDB stop reply: %r" % stop)

    @staticmethod
    def packet(payload):
        checksum = sum(payload.encode("latin1")) & 0xFF
        return ("$" + payload + "#%02x" % checksum).encode("latin1")

    def _read_packet(self, timeout=6.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            start = self.buf.find(b"$")
            if start >= 0:
                end = self.buf.find(b"#", start)
                if end >= 0 and len(self.buf) >= end + 3:
                    payload = bytes(self.buf[start + 1:end]).decode("latin1")
                    got = self.buf[end + 1:end + 3].decode("latin1", "replace")
                    del self.buf[:end + 3]
                    want = "%02x" % (sum(payload.encode("latin1")) & 0xFF)
                    if got.lower() != want:
                        raise SmokeError("bad GDB checksum")
                    return payload
            try:
                self.sock.settimeout(max(0.1, deadline - time.time()))
                data = self.sock.recv(4096)
            except socket.timeout:
                break
            except OSError as e:
                raise SmokeError("GDB read failed: %s" % e)
            if not data:
                break
            self.buf.extend(data)
        raise SmokeError("GDB packet timed out")

    def cmd(self, payload):
        self.sock.sendall(self.packet(payload))
        return self._read_packet()

    def read_mem(self, addr, length):
        reply = self.cmd("m%x,%x" % (addr, length))
        try:
            data = bytes.fromhex(reply)
        except ValueError:
            raise SmokeError("bad GDB memory reply: %r" % reply)
        if len(data) != length:
            raise SmokeError("short GDB memory reply")
        return data

    def write_mem(self, addr, data):
        reply = self.cmd("M%x,%x:%s" % (addr, len(data), data.hex()))
        if reply != "OK":
            raise SmokeError("GDB memory write failed: %r" % reply)

    def cont(self):
        self.sock.sendall(self.packet("c"))

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass


def find_symbol_addr(name):
    """Resolve a symbol in bin/kernel.elf (ELF64, SHT_SYMTAB)."""
    elf_path = os.path.join(ROOT, "bin", "kernel.elf")
    try:
        with open(elf_path, "rb") as f:
            data = f.read()
    except OSError:
        return None
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
        return None
    try:
        shoff = struct.unpack_from("<Q", data, 0x28)[0]
        shentsize = struct.unpack_from("<H", data, 0x3A)[0]
        shnum = struct.unpack_from("<H", data, 0x3C)[0]
    except struct.error:
        return None
    sections = []
    for i in range(shnum):
        off = shoff + i * shentsize
        if off + 64 > len(data):
            return None
        sections.append(struct.unpack_from("<IIQQQQIIQQ", data, off))
    for sec in sections:
        if sec[1] != 2:  # SHT_SYMTAB
            continue
        if sec[6] >= len(sections):
            continue
        strtab = sections[sec[6]]
        entsize = sec[9] or 24
        for off in range(0, sec[5], entsize):
            pos = sec[4] + off
            if pos + 24 > len(data):
                break
            st_name, _info, _other, _shndx, st_value, _size = \
                struct.unpack_from("<IBBHQQ", data, pos)
            name_start = strtab[4] + st_name
            name_end = data.find(b"\x00", name_start)
            if name_end < 0:
                continue
            if data[name_start:name_end].decode("latin1") == name:
                return st_value
    return None


def wait_for_boot(proc, serial_path, markers, timeout):
    """Poll the serial log until a marker appears, a fatal marker appears,
    QEMU exits, or the timeout expires."""
    fatal = ("PANIC", "exc vec=", "no linear framebuffer",
             "A20: enable failed", "disk read error", "storage: umdfs mount failed")
    deadline = time.time() + timeout
    text = ""
    while time.time() < deadline:
        if proc.poll() is not None:
            return read_serial(serial_path), "qemu exited (code %s)" % proc.returncode
        text = read_serial(serial_path)
        for marker in markers:
            if marker in text:
                return text, None
        for marker in fatal:
            if marker in text:
                return text, marker
        time.sleep(0.12)
    return text, "timeout"


def early_boot_failure(text):
    if "" == text.strip():
        return True
    if "no linear framebuffer" in text:
        return True
    if "A20: enable failed" in text:
        return True
    if "disk read error" in text:
        return True
    if "[kernel]" not in text and "login ok" not in text:
        return True
    return False


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        raise SmokeError("QEMU screendump is not P6 PPM: %s" % path)
    pos = 2
    values = []
    size = len(data)
    while len(values) < 3:
        while pos < size and data[pos] in b" \t\r\n":
            pos += 1
        if pos >= size:
            raise SmokeError("truncated PPM header")
        if data[pos:pos + 1] == b"#":
            nl = data.find(b"\n", pos)
            if nl < 0:
                raise SmokeError("truncated PPM comment")
            pos = nl + 1
            continue
        start = pos
        while pos < size and data[pos] not in b" \t\r\n":
            pos += 1
        try:
            values.append(int(data[start:pos]))
        except ValueError:
            raise SmokeError("bad PPM header")
    if data[pos:pos + 2] == b"\r\n":
        pos += 2
    elif pos < size and data[pos] in b" \t\r\n":
        pos += 1
    width, height, maxval = values
    if maxval != 255:
        raise SmokeError("unsupported PPM maxval %d" % maxval)
    need = width * height * 3
    pixels = data[pos:pos + need]
    if len(pixels) != need:
        raise SmokeError("truncated PPM pixels (%d != %d)" % (len(pixels), need))
    return width, height, pixels


def analyze_rgb(width, height, pixels):
    total = width * height
    step = max(1, int((total / 200000.0) ** 0.5))
    colors = set()
    count = 0
    lum_sum = 0
    lum_sq = 0
    for y in range(0, height, step):
        row = y * width * 3
        for x in range(0, width, step):
            i = row + x * 3
            r = pixels[i]
            g = pixels[i + 1]
            b = pixels[i + 2]
            colors.add((r << 16) | (g << 8) | b)
            lum = (r * 299 + g * 587 + b * 114) // 1000
            lum_sum += lum
            lum_sq += lum * lum
            count += 1
    mean = lum_sum / float(count)
    variance = lum_sq / float(count) - mean * mean
    return {
        "width": width,
        "height": height,
        "colors": len(colors),
        "variance": variance,
        "mean": mean,
        "samples": count,
        "step": step,
    }


def save_png(path, width, height, pixels):
    stride = width * 3
    raw = bytearray((stride + 1) * height)
    src = 0
    dst = 0
    for _y in range(height):
        raw[dst] = 0
        dst += 1
        raw[dst:dst + stride] = pixels[src:src + stride]
        src += stride
        dst += stride

    def chunk(kind, payload):
        crc = zlib.crc32(kind + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", crc)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def screendump_check(qmp, png_path, ppm_path):
    qmp.screendump(ppm_path)
    width, height, pixels = read_ppm(ppm_path)
    info = analyze_rgb(width, height, pixels)
    save_png(png_path, width, height, pixels)
    info["path"] = png_path
    return info


def image_note(info):
    return "%dx%d, colors=%d, variance=%.1f, samples=%d" % (
        info["width"], info["height"], info["colors"],
        info["variance"], info["samples"])


def image_non_uniform(info):
    # A solid/2-colour screen (BIOS text error) fails both tests.
    return info["colors"] > 20 and info["variance"] > 20.0


def media_entries(tag):
    floppy = os.path.join(ROOT, "UMDos %s floppy.img" % tag)
    hdd = os.path.join(ROOT, "UMDos %s hdd.img" % tag)
    iso = os.path.join(ROOT, "UMDos %s.iso" % tag)
    return [
        ("floppy", floppy,
         ["-drive", "format=raw,file=%s,if=floppy" % floppy, "-boot", "a"], 0),
        ("hdd", hdd,
         ["-drive", "format=raw,file=%s,if=ide" % hdd, "-boot", "c"], 0),
        ("iso", iso,
         ["-cdrom", iso, "-boot", "d"], 6),
    ]


def run_serial_media(qemu, name, img, extra, seconds, retries, tmp):
    attempts = retries + 1
    for attempt in range(1, attempts + 1):
        serial_path = os.path.join(tmp, "%s-%d.txt" % (name, attempt))
        p = None
        try:
            p = start_qemu(base_cmd(qemu, serial_path) + extra)
            started = time.time()
            text, reason = wait_for_boot(
                p, serial_path,
                ("[kernel] login ready", "login ok, desktop"),
                seconds)
            elapsed = time.time() - started
        except SmokeError as e:
            log("  %-8s FAIL  %s" % (name, e))
            return False
        finally:
            stop_qemu(p)

        bad = ("PANIC" in text) or ("exc vec=" in text)
        ok = (("[kernel] login ready" in text) or ("login ok, desktop" in text)) and not bad
        if ok:
            log("  %-8s PASS  (login ready after %s)" % (name, fmt_seconds(elapsed)))
            return True

        if bad:
            log("  %-8s FAIL  (PANIC/exception)" % name)
            print_tail(text)
            return False

        if attempt < attempts and early_boot_failure(text):
            log("  %-8s RETRY %d/%d  (%s)" % (name, attempt, attempts, reason))
            time.sleep(0.6)
            continue

        log("  %-8s FAIL  (%s)" % (name, reason))
        print_tail(text)
        return False
    return False


def apply_workaround(qmp, gdb_port):
    addr = find_symbol_addr("irq_seen")
    if addr is None:
        raise SmokeError("cannot resolve irq_seen in bin/kernel.elf")
    gdb = GdbRsp(gdb_port)
    # Mask IRQ1 at the 8259 so the now-working interrupt path cannot race the
    # polling fallback we are about to enable.  PIT (IRQ0) and the cascade stay
    # enabled.
    out = qmp.hmp("i /b 0x21")
    match = re.search(r"=\s*0x([0-9a-fA-F]+)", out)
    if not match:
        raise SmokeError("cannot read PIC mask: %r" % out)
    old_mask = int(match.group(1), 16)
    new_mask = old_mask | 0x02
    qmp.hmp("o /b 0x21 0x%02x" % new_mask)
    before = gdb.read_mem(addr, 4)
    gdb.write_mem(addr, b"\x00\x00\x00\x00")
    after = gdb.read_mem(addr, 4)
    if after != b"\x00\x00\x00\x00":
        raise SmokeError("irq_seen write verification failed: %s" % after.hex())
    gdb.cont()
    time.sleep(0.25)
    return gdb, addr, before, old_mask, new_mask


def send_login_keys(qmp):
    for key in LOGIN_KEYS:
        qmp.sendkey(key, delay=0.12)


def run_interactive_media(qemu, name, img, extra, args, tmp):
    attempts = args.boot_retries + 1
    suffix = "" if name == "floppy" else "-" + name
    log("Interactive login (%s):" % name)
    for attempt in range(1, attempts + 1):
        serial_path = os.path.join(tmp, "login-%s-%d.txt" % (name, attempt))
        qmp_port = free_port()
        gdb_port = free_port() if args.workaround_if0 else None
        p = None
        qmp = None
        gdb = None
        text = ""
        try:
            p = start_qemu(base_cmd(qemu, serial_path, qmp_port, gdb_port) + extra)
            started = time.time()
            text, reason = wait_for_boot(
                p, serial_path,
                ("[kernel] login ready", "[kernel] login ok, desktop"),
                args.login_timeout)
            boot_elapsed = time.time() - started
            if "[kernel] login ready" not in text and "[kernel] login ok, desktop" not in text:
                raise SmokeError("login screen not reached (%s)" % reason)
            if ("PANIC" in text) or ("exc vec=" in text):
                raise SmokeError("PANIC before login")

            qmp = Qmp(qmp_port)
            log("  boot      login ready after %s" % fmt_seconds(boot_elapsed))

            time.sleep(0.4)
            login_ppm = os.path.join(tmp, "%s-login.ppm" % name)
            login_png = os.path.join(args.shots_dir, "qemu-smoke-login%s.png" % suffix)
            login_info = screendump_check(qmp, login_png, login_ppm)
            log("  login     %s" % image_note(login_info))

            if args.workaround_if0:
                gdb, addr, before, old_mask, new_mask = apply_workaround(qmp, gdb_port)
                log("  workaround irq_seen @0x%X: %s -> 00000000 via GDB; "
                    "PIC mask 0x%02X -> 0x%02X (IRQ1 masked) [TEST ONLY]" % (
                        addr, before.hex(), old_mask, new_mask))

            send_login_keys(qmp)
            log("  keys      %s<TAB>%s<ENTER> (11 sendkey via QMP)" % (LOGIN_USER, LOGIN_PASS))

            deadline = time.time() + args.login_wait
            login_ok = False
            login_bad = False
            while time.time() < deadline:
                text = read_serial(serial_path)
                if "[kernel] login ok, desktop" in text:
                    login_ok = True
                    break
                if ("PANIC" in text) or ("exc vec=" in text):
                    login_bad = True
                    break
                if ("auth fail" in text) or ("login: locked" in text):
                    login_bad = True
                    break
                time.sleep(0.12)

            if not login_ok:
                log("  login     FAIL  (%s)" % ("auth fail/locked" if login_bad else "timeout"))
                print_tail(text)
                try:
                    irq = qmp.hmp("info irq")
                    regs = qmp.hmp("info registers")
                    rfl = [line for line in regs.splitlines() if "RFL=" in line]
                    log("  diagnostics:")
                    log("    " + (rfl[0].strip() if rfl else "RFL unavailable"))
                    for line in irq.splitlines()[:14]:
                        if line.strip():
                            log("    irq " + line.strip())
                except Exception:
                    pass
                if not args.workaround_if0 and "login ready" in text and "auth fail" not in text:
                    log("  hint      guest accepted no keystrokes; this is the pre-fix")
                    log("            kernel IF=0-after-ring3 symptom (see src/kernel/switch.asm).")
                    log("            --workaround-if0 is available as a TEST-ONLY fallback.")
                if attempt < attempts and early_boot_failure(text) and not login_bad:
                    log("  retry     %d/%d" % (attempt, attempts))
                    time.sleep(0.6)
                    continue
                log("  RESULT    FAIL")
                return False

            log("  login     [kernel] login ok as %s" % LOGIN_USER)
            log("  desktop   [kernel] login ok, desktop")

            time.sleep(0.8)
            final_text = read_serial(serial_path)
            text = final_text
            raw_login = [line.strip() for line in final_text.splitlines()
                         if "[kernel] login ok as " in line]
            raw_desktop = [line.strip() for line in final_text.splitlines()
                           if "[kernel] login ok, desktop" in line]
            if raw_login:
                log("  serial    " + raw_login[0])
            if raw_desktop:
                log("  serial    " + raw_desktop[0])
            if ("PANIC" in final_text) or ("exc vec=" in final_text):
                log("  FAIL      PANIC after desktop")
                print_tail(final_text)
                log("  RESULT    FAIL")
                return False
            desk_ppm = os.path.join(tmp, "%s-desktop.ppm" % name)
            desk_png = os.path.join(args.shots_dir, "qemu-smoke-desktop%s.png" % suffix)
            desk_info = screendump_check(qmp, desk_png, desk_ppm)
            log("  shot      %s" % image_note(desk_info))
            if not image_non_uniform(desk_info):
                log("  pixels    FAIL  screenshot is (almost) single-colour")
                log("  RESULT    FAIL")
                return False
            log("  pixels    PASS  non-uniform desktop screenshot")
            if args.workaround_if0:
                log("  RESULT    PASS (with --workaround-if0 TEST-ONLY workaround)")
            else:
                log("  RESULT    PASS (strict, no workaround)")
            return True
        except SmokeError as e:
            log("  FAIL      %s" % e)
            if text:
                print_tail(text)
            if attempt < attempts and early_boot_failure(text):
                log("  retry     %d/%d" % (attempt, attempts))
                time.sleep(0.6)
                continue
            log("  RESULT    FAIL")
            return False
        finally:
            stop_qemu(p, qmp, gdb)


def find_installer_iso(explicit):
    if explicit:
        return explicit
    tag = version_tag()
    candidates = []
    if tag:
        candidates.append(os.path.join(ROOT, "UMDos installer %s.iso" % tag))
    candidates.extend(sorted(glob.glob(os.path.join(ROOT, "UMDos installer *.iso"))))
    for path in candidates:
        if os.path.exists(path):
            return path
    return None


def run_installer(qemu, iso, args, tmp):
    if not iso:
        log("  ISO       WARN  not found (run: python tools/build_installer.py)")
        log("  RESULT    WARN (non-fatal, installer check skipped)")
        return None
    if not os.path.exists(iso):
        log("  ISO       WARN  missing: %s" % iso)
        log("  RESULT    WARN (non-fatal, installer check skipped)")
        return None

    serial_path = os.path.join(tmp, "installer.txt")
    debug_path = os.path.join(tmp, "installer.debugcon")
    qmp_port = free_port()
    qmp = None
    p = None
    cmd = base_cmd(qemu, serial_path, qmp_port) + [
        "-cdrom", iso, "-boot", "d", "-debugcon", "file:" + debug_path]
    try:
        p = start_qemu(cmd)
        qmp = Qmp(qmp_port)
        marker = False
        deadline = time.time() + args.installer_seconds
        while time.time() < deadline:
            if b"\x40" in read_bytes(debug_path):
                marker = True
                break
            if p.poll() is not None:
                break
            time.sleep(0.2)
        time.sleep(0.8)

        ppm_path = os.path.join(tmp, "installer.ppm")
        png_path = os.path.join(args.shots_dir, "qemu-smoke-installer.png")
        info = screendump_check(qmp, png_path, ppm_path)
        serial_text = read_serial(serial_path)
        dbg = read_bytes(debug_path)

        log("  ISO       %s" % os.path.basename(iso))
        log("  serial    %d bytes%s" % (
            len(serial_text.encode("latin1", "replace")),
            " (installer has no serial output by design)" if not serial_text else ""))
        if serial_text:
            print_tail(serial_text, limit=8, indent="    ")
        log("  debugcon  %s%s" % (
            dbg.hex() if dbg else "(empty)",
            "  <- 0x40 welcome marker" if marker else "  (no 0x40 marker)"))
        log("  shot      %s" % image_note(info))

        if marker and image_non_uniform(info):
            log("  RESULT    PASS (debugcon 0x40 + non-uniform screen)")
            return True
        if marker:
            log("  RESULT    WARN (debugcon 0x40 marker seen, but screen is single-colour)")
            return False
        if image_non_uniform(info):
            log("  RESULT    PASS (no 0x40 marker, non-uniform screen)")
            return True
        log("  RESULT    WARN (no 0x40 marker and screen is single-colour; non-fatal)")
        return False
    except SmokeError as e:
        log("  FAIL      %s" % e)
        log("  RESULT    WARN (non-fatal installer check failed)")
        return False
    finally:
        stop_qemu(p, qmp)


def main():
    ap = argparse.ArgumentParser(description="UMDos real-QEMU smoke test")
    ap.add_argument("--qemu", default=None, help="qemu-system-x86_64 path")
    ap.add_argument("--seconds", type=int, default=9,
                    help="serial-smoke boot budget (default 9)")
    ap.add_argument("--interactive", action="store_true",
                    help="send user<TAB>umdos<ENTER> on the floppy login screen")
    ap.add_argument("--all-interactive", action="store_true",
                    help="interactive login on floppy+HDD+ISO (implies --interactive)")
    ap.add_argument("--workaround-if0", action="store_true",
                    help="TEST ONLY: clear kernel irq_seen via GDB to force the "
                         "polling fallback (never enable for release acceptance)")
    ap.add_argument("--installer", action="store_true",
                    help="optional, non-fatal installer ISO smoke")
    ap.add_argument("--installer-iso", default=None, help="installer ISO path")
    ap.add_argument("--installer-seconds", type=int, default=12,
                    help="installer boot budget (default 12)")
    ap.add_argument("--boot-retries", type=int, default=2,
                    help="extra attempts for the QEMU VBE early-boot flake (default 2)")
    ap.add_argument("--login-timeout", type=int, default=25,
                    help="seconds to reach the login screen (default 25)")
    ap.add_argument("--login-wait", type=int, default=12,
                    help="seconds to wait for login ok after sendkey (default 12)")
    ap.add_argument("--shots-dir", default=SHOTS, help="screenshot output directory")
    ap.add_argument("--keep-temp", action="store_true",
                    help="keep temporary serial logs / PPM screenshots")
    args = ap.parse_args()

    if args.all_interactive:
        args.interactive = True
    if args.workaround_if0 and not args.interactive:
        log("NOTE: --workaround-if0 has no effect without --interactive")

    qemu = find_qemu(args.qemu)
    if not qemu:
        log("RESULT: FAIL - qemu-system-x86_64 not found")
        return 1
    os.makedirs(args.shots_dir, exist_ok=True)

    tag = version_tag()
    tmp = tempfile.mkdtemp(prefix="umdos-smoke-")
    started_all = time.time()
    log("QEMU:  " + qemu)
    log("ROOT:  " + ROOT)
    log("VERSION: " + (tag or "(missing)"))
    log("TEMP:  " + tmp)
    log("")

    media = media_entries(tag)
    media_results = {}
    log("Serial smoke:")
    for name, img, extra, extra_seconds in media:
        if not os.path.exists(img):
            log("  %-8s SKIP  (missing %s)" % (name, os.path.basename(img)))
            media_results[name] = False
            continue
        media_results[name] = run_serial_media(
            qemu, name, img, extra, args.seconds + extra_seconds,
            args.boot_retries, tmp)

    interactive_results = {}
    if args.interactive:
        names = ["floppy", "hdd", "iso"] if args.all_interactive else ["floppy"]
        log("")
        for name, img, extra, _extra_seconds in media:
            if name not in names:
                continue
            if not os.path.exists(img):
                log("Interactive login (%s):" % name)
                log("  SKIP      (missing image)")
                interactive_results[name] = False
                continue
            interactive_results[name] = run_interactive_media(
                qemu, name, img, extra, args, tmp)
            log("")
    else:
        log("")
        log("Interactive login: SKIP (use --interactive)")

    installer_result = None
    if args.installer:
        log("Installer smoke (optional):")
        iso = find_installer_iso(args.installer_iso)
        installer_result = run_installer(qemu, iso, args, tmp)
        log("")

    mandatory = list(media_results.values()) + list(interactive_results.values())
    ok = all(mandatory) if mandatory else True
    elapsed_all = time.time() - started_all
    summary = []
    summary.append("media=%d/%d" % (sum(1 for v in media_results.values() if v),
                                     len(media_results)))
    if args.interactive:
        summary.append("interactive=%d/%d" % (
            sum(1 for v in interactive_results.values() if v),
            len(interactive_results)))
    else:
        summary.append("interactive=skip")
    if args.installer:
        if installer_result is True:
            summary.append("installer=PASS")
        elif installer_result is False:
            summary.append("installer=WARN")
        else:
            summary.append("installer=SKIP")
    else:
        summary.append("installer=skip")

    if args.workaround_if0 and args.interactive:
        log("NOTE: --workaround-if0 was enabled (TEST ONLY; not a release-acceptance run).")
    log("RESULT: %s  (%s)  elapsed=%s" % (
        "PASS" if ok else "FAIL", ", ".join(summary), fmt_seconds(elapsed_all)))

    if args.keep_temp:
        log("kept temp dir: " + tmp)
    else:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
