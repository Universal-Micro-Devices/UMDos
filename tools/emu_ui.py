#!/usr/bin/env python3
"""驱动 64 位 C 内核的图形界面（Unicorn 模拟器）。

流程：启动画面 -> 登录 -> 桌面 -> 文件管理器 -> 选中/预览 -> 双击打开编辑器
      -> 输入并保存 -> 进入/返回子目录 -> 第二个窗口 -> 拖动窗口。

与旧版脚本的区别：
  * 鼠标移动一律使用**绝对坐标**：光标跟踪从 (w//2, h//2) 开始，move_to()
    根据当前已跟踪位置计算相对位移；移动后直接从内核静态变量 cur_x/cur_y
    （通过 bin/kernel.elf 符号表解析）读回真实光标位置做断言，防止被 UI 边界
    静默钳位后继续“假绿”。
  * 每一步操作后断言 ui.c 里的 DBG marker（0xE9 端口），并额外断言窗口
    几何/选中行/编辑器缓冲/磁盘 UMDFS 内容。
  * 不同阶段的截图保存到 shots/，并断言关键截图 SHA256/像素不同。
  * 失败时打印诊断并输出 RESULT: FAIL，进程退出码非 0。

坐标/几何常量的来源均标注在 src/kernel/ui.c 的行号上。
本脚本不修改内核源码。唯一的内核内存写入是 input.c 的轮询回退标志 irq_seen：
Unicorn 没有 IRQ1 模型，且其 iretq 无特权级切换时也会错误地弹出 SS/RSP，所以
不能通过投递 IRQ1 来输入键盘；在鼠标事件把 irq_seen 置 1 后，需要把它清 0，
内核才会继续走键盘轮询回退。详见 rearm_keyboard()。
"""
import hashlib
import os
import struct
import sys
import time
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import emu
from emu import Machine, keycodes, list_addr, OUT
from unicorn import (Uc, UC_ARCH_X86, UC_MODE_64, UC_HOOK_INSN, UC_HOOK_INTR,
                     UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE,
                     UC_HOOK_CODE, UcError)
from unicorn.x86_const import *
from PIL import Image
import numpy as np

BIN = emu.BIN
SHOTS = os.path.join(emu.ROOT, "shots")
os.makedirs(SHOTS, exist_ok=True)

# ============================================================================
# UI 常量（来源：src/kernel/ui.c，屏幕 800x600 由 loader.asm 的 best600 选择）
# ============================================================================
SCREEN_W, SCREEN_H = 800, 600
CURSOR_START = (SCREEN_W // 2, SCREEN_H // 2)      # ui.c:448-449, 2136-2137
CURSOR_MAX_X = SCREEN_W - 9                       # ui.c:142
CURSOR_MAX_Y = SCREEN_H - 15                      # ui.c:143

ICON_X, ICON_Y = 40, 14                           # ui.c:548-549
# in_rect(cur_x, cur_y, ICON_X-16, ICON_Y-8, 72, 66)  ui.c:1962
PC_ICON_CLICK = (ICON_X, ICON_Y + 26)             # (40, 40) 落在 24..96, 6..72 内

FM_W, FM_H = 620, 430                             # ui.c:772-773
FM_FIRST_POS = (90, 50)                           # ui.c:774-775 (nz=0)
FM_SECOND_POS = (120, 74)                         # ui.c:774-775 (nz=1)
ED_W, ED_H = 640, 440                             # ui.c:791-792
ED_POS = (110, 84)                                # ui.c:793-794 (nz=1)
LIST_X = 200                                      # ui.c:2015-2025: 行点击区 tx+10 .. tx+list_w-20
LIST_ROW0_Y = 156                                 # list_y=ty+90, ry=+2, 行高 30, 点击高 28
LIST_ROW_H = 30                                   # ui.c:901
MOTD_ROW = 1                                      # 根目录第 2 行 MOTD.TXT
DOCS_ROW = 5                                      # 根目录第 6 行 DOCS（P20/P21 新增 CHIME.WAV 后）
DOCS_ROW_Y = LIST_ROW0_Y + DOCS_ROW * LIST_ROW_H  # 306
MOTD_ROW_Y = LIST_ROW0_Y + MOTD_ROW * LIST_ROW_H  # 186
DRAG_START = (200, 95)                            # 第二个 FM 窗口 (120,74) 的标题栏内

ROOT_DIR = 0xFFFFFFFF                             # fs.c / ui.c 的根目录哨兵
WT_FM, WT_ED = 1, 2                               # ui.c:505-506
MAX_WIN = 4                                       # ui.c:504
WIN_STRUCT_SIZE = 92                              # uwnd: 8*4 + 40 + 5*4
EBUF_SLOT = 4096                                  # ui.c:526

# DBG(c) -> outb(0xE9, c)，见 ui.c:25
MARK_SRC = {
    0x10: "ui.c:245  splash_static",
    0x14: "ui.c:306  splash done",
    0x20: "ui.c:452  login ready",
    0x30: "ui.c:2141 desktop ready",
    0x31: "ui.c:1761/1963 win_open_fm",
    0x32: "ui.c:1768/1967 desktop focus lost / terminal",
    0x33: "ui.c:2032 FM row selected",
    0x34: "ui.c:1577 FM open -> editor",
    0x35: "ui.c:1619 ed_save",
    0x39: "ui.c:1996 window close",
    0x3A: "ui.c:1563 fm_enter_dir",
    0x3B: "ui.c:1608 fm_up",
    0x3C: "ui.c:2179 mouse release / drag end",
    0x3D: "ui.c:2168 drag move",
    0x3F: "ui.c:2003 drag start",
}


class UIFlowError(Exception):
    pass


SHOT_INFO = {}


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def save_shot(k, tag):
    path = os.path.join(SHOTS, tag + ".png")
    k.shot(path)
    digest = sha256_file(path)
    img = Image.open(path)
    if img.size != (k.w, k.h):
        raise UIFlowError("screenshot %s size %s != screen %dx%d" %
                          (path, img.size, k.w, k.h))
    SHOT_INFO[tag] = (path, digest, img.size)
    print("  [SHOT] %-22s %4dx%-4d sha256=%s" %
          (tag + ".png", k.w, k.h, digest[:16]))
    return path, digest


def pixel_diff(tag1, tag2):
    a = np.asarray(Image.open(SHOT_INFO[tag1][0]).convert("RGB"), dtype=np.int16)
    b = np.asarray(Image.open(SHOT_INFO[tag2][0]).convert("RGB"), dtype=np.int16)
    if a.shape != b.shape:
        return -1
    return int(np.any(a != b, axis=2).sum())


def load_elf_symbols(path):
    """解析 ELF64 .symtab；返回 name -> (value, size, shndx)。"""
    d = open(path, "rb").read()
    if d[:4] != b"\x7fELF" or d[4] != 2:
        raise UIFlowError("%s is not an ELF64 file" % path)
    e_shoff = struct.unpack_from("<Q", d, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", d, 0x3A)[0]
    e_shnum = struct.unpack_from("<H", d, 0x3C)[0]
    e_shstrndx = struct.unpack_from("<H", d, 0x3E)[0]
    if not (e_shoff and e_shentsize and e_shnum and e_shstrndx < e_shnum):
        raise UIFlowError("%s has no section table" % path)
    sh = [struct.unpack_from("<IIQQQQIIQQ", d, e_shoff + i * e_shentsize)
          for i in range(e_shnum)]

    def sec_name(idx):
        o = sh[e_shstrndx][4] + idx
        return d[o:d.index(b"\0", o)].decode("ascii", "replace")

    sections = {sec_name(s[0]): s for s in sh}
    if ".symtab" not in sections or ".strtab" not in sections:
        raise UIFlowError("%s has no .symtab/.strtab (rebuild with debug symbols)" % path)
    symtab, strtab = sections[".symtab"], sections[".strtab"]
    symd = d[symtab[4]:symtab[4] + symtab[5]]
    strd = d[strtab[4]:strtab[4] + strtab[5]]
    entsize = symtab[9] or 24
    out = {}
    for i in range(symtab[5] // entsize):
        off = i * entsize
        if off + 24 > len(symd):
            break
        nameoff, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", symd, off)
        if nameoff >= len(strd):
            continue
        end = strd.find(b"\0", nameoff)
        if end < 0:
            continue
        name = strd[nameoff:end].decode("ascii", "replace")
        if name and value:
            out[name] = (value, size, shndx)
    return out


# ---------------------------------------------------------------------------
# UMDFS 只读解析，用于交付要求的“文件系统状态断言”（不改磁盘）
# ---------------------------------------------------------------------------
def fs_entries(img, lba=512):
    sb = bytes(img[lba * 512:(lba + 1) * 512])
    if len(sb) < 512 or sb[:6] != b"UMDFS1":
        raise UIFlowError("disk image has no UMDFS1 superblock at LBA %d" % lba)
    block_size, block_count, file_count, data_start, dirent_block, dirent_count = \
        struct.unpack_from("<6I", sb, 8)
    if block_size != 512:
        raise UIFlowError("unexpected UMDFS block size %d" % block_size)
    out = []
    for i in range(dirent_count):
        off = (lba + dirent_block) * block_size + i * 64
        raw = bytes(img[off:off + 64])
        if len(raw) < 64 or not raw[40]:
            continue
        name = raw[:32].split(b"\0")[0].decode("ascii", "replace")
        size, first = struct.unpack_from("<II", raw, 32)
        typ = raw[41]
        parent = struct.unpack_from("<I", raw, 44)[0]
        if name:
            out.append(dict(index=i, name=name, size=size, first=first,
                            type=typ, parent=parent))
    return out


def fs_read_file(img, name, lba=512):
    for e in fs_entries(img, lba):
        if e["name"] != name or e["type"] != 0:
            continue
        start = lba * 512 + e["first"] * 512
        data = bytes(img[start:start + e["size"]])
        return e, data
    return None, None


# ---------------------------------------------------------------- 扫描码集 1
SC = {
    '1': 0x02, '2': 0x03, '3': 0x04, '4': 0x05, '5': 0x06, '6': 0x07,
    '7': 0x08, '8': 0x09, '9': 0x0A, '0': 0x0B,
    '-': 0x0C, '=': 0x0D, '\b': 0x0E, '\t': 0x0F,
    'q': 0x10, 'w': 0x11, 'e': 0x12, 'r': 0x13, 't': 0x14, 'y': 0x15,
    'u': 0x16, 'i': 0x17, 'o': 0x18, 'p': 0x19, '[': 0x1A, ']': 0x1B,
    '\n': 0x1C, '\r': 0x1C,
    'a': 0x1E, 's': 0x1F, 'd': 0x20, 'f': 0x21, 'g': 0x22, 'h': 0x23,
    'j': 0x24, 'k': 0x25, 'l': 0x26, ';': 0x27, "'": 0x28, '`': 0x29,
    '\\': 0x2B,
    'z': 0x2C, 'x': 0x2D, 'c': 0x2E, 'v': 0x2F, 'b': 0x30, 'n': 0x31,
    'm': 0x32, ',': 0x33, '.': 0x34, '/': 0x35, ' ': 0x39,
    '\x1b': 0x01,
}


class Marker(Exception):
    pass


class Kernel:
    def __init__(self, mem, fb_base=0xFD000000, w=1280, h=720, disk_bytes=None):
        self.mu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.mu.mem_map(0, 64 * 1024 * 1024)   # P4：映射 64MB 物理内存
        self.mu.mem_map(fb_base, 0x1000000)
        # P16: AHCI controller MMIO + PCI config
        self.ahci_base = 0xFE000000
        self.mu.mem_map(self.ahci_base, 0x2000)
        self.ahci_regs = bytearray(0x2000)
        self.pci_addr = 0
        self._ahci_init_regs()
        self._ahci_sync_all()
        self.mu.hook_add(UC_HOOK_MEM_WRITE, self.on_ahci_write, None,
                         self.ahci_base, self.ahci_base + 0x2000)
        # 读也走 hook：unicorn 在 write hook 里回写 MMIO 不保证立即对 CPU 可见
        self.mu.hook_add(UC_HOOK_MEM_READ, self.on_ahci_read, None,
                         self.ahci_base, self.ahci_base + 0x2000)
        self.mu.mem_write(0, mem)
        # bootinfo.env_flags(+112) bit0：模拟器没有 GDT/IDT 模型，让内核跳过 ring3
        self.mu.mem_write(0x7000 + 112, struct.pack("<I", 1))
        self.fb = fb_base
        self.w, self.h = w, h
        self.queue = []
        self.cmos_idx = 0
        self.vsec = 10
        self.keys = []
        for r, v in ((UC_X86_REG_CS, 0x08), (UC_X86_REG_DS, 0), (UC_X86_REG_ES, 0),
                     (UC_X86_REG_SS, 0), (UC_X86_REG_RSP, 0x90000),
                     (UC_X86_REG_CR0, 0x80000001), (UC_X86_REG_CR3, 0x1000),
                     (UC_X86_REG_CR4, 0x20), (UC_X86_REG_EFLAGS, 2)):
            self.mu.reg_write(r, v)
        self.mu.hook_add(UC_HOOK_INSN, self.on_in, object(), 1, 0, UC_X86_INS_IN)
        self.mu.hook_add(UC_HOOK_INTR, self.on_intr)
        self.mu.hook_add(UC_HOOK_INSN, self.on_out, object(), 1, 0, UC_X86_INS_OUT)
        self.log = []
        self.serial = ""
        self.powered_off = False
        self.rebooted = False
        if disk_bytes is None:
            self.img = bytearray(open(emu.IMG, "rb").read())
        else:
            self.img = bytearray(disk_bytes)
        self.img2 = bytearray(2048 * 512)
        self.img2[0:8] = b"UMD2SATA"
        self.img2[510] = 0x55
        self.img2[511] = 0xAA
        self.ata_lba = 0
        self.ata_cnt = 1
        self.ata_buf = b''
        self.ata_pos = 0
        self.ata_drq = False
        self.ata_write = False
        self.ata_master = 1

    # ---- 中断投递（Unicorn 不模拟 IDT 中断，这里按门描述符手工压栈跳转） ----
    def idt_base(self):
        return struct.unpack_from("<I", self.mu.mem_read(0x706C, 4), 0)[0]

    def deliver_int(self, vec):
        base = self.idt_base()
        if not base:
            return False
        g = bytes(self.mu.mem_read(base + vec * 16, 16))
        off_lo = g[0] | (g[1] << 8)
        off_mid = g[6] | (g[7] << 8)
        off_hi = struct.unpack_from("<I", g, 8)[0]
        target = off_lo | (off_mid << 16) | (off_hi << 32)
        if not target:
            return False
        rsp = self.mu.reg_read(UC_X86_REG_RSP)
        rflags = self.mu.reg_read(UC_X86_REG_EFLAGS)
        cs = self.mu.reg_read(UC_X86_REG_CS)
        rip = self.mu.reg_read(UC_X86_REG_RIP)
        if cs & 3:
            # ring3 -> ring0：切到内核栈，并按 CPU 的顺序压 SS/RSP/RFLAGS/CS/RIP
            ss = self.mu.reg_read(UC_X86_REG_SS)
            old_rsp = rsp
            rsp = 0x90000
            for val in (ss, old_rsp, rflags, cs, rip):
                rsp -= 8
                self.mu.mem_write(rsp, struct.pack("<Q", val))
            self.mu.reg_write(UC_X86_REG_SS, 0x10)
            self.mu.reg_write(UC_X86_REG_CS, 0x08)   # 中断门把 CPL 切回 ring0
        else:
            for val in (rflags, cs, rip):
                rsp -= 8
                self.mu.mem_write(rsp, struct.pack("<Q", val))
        self.mu.reg_write(UC_X86_REG_RSP, rsp)
        self.mu.reg_write(UC_X86_REG_RIP, target)
        return True

    def on_intr(self, mu, intno, ud):
        self.deliver_int(intno)

    # ---- I/O ----
    def ata_command(self, cmd):
        if cmd == 0xEC:                                  # IDENTIFY
            if not self.ata_master:
                self.ata_buf = b''
                self.ata_drq = False
                self.ata_write = False
                return
            idb = bytearray(512)
            struct.pack_into("<H", idb, 0, 0x0040)
            secs = len(self.img) // 512
            struct.pack_into("<H", idb, 120, secs & 0xFFFF)
            struct.pack_into("<H", idb, 122, (secs >> 16) & 0xFFFF)
            self.ata_buf = bytes(idb)
            self.ata_pos = 0
            self.ata_drq = True
            self.ata_write = False
        elif cmd == 0x20:                                # READ SECTORS
            off = self.ata_lba * 512
            self.ata_buf = bytes(self.img[off:off + self.ata_cnt * 512])
            self.ata_pos = 0
            self.ata_drq = True
            self.ata_write = False
        elif cmd == 0x30:                                # WRITE SECTORS
            self.ata_buf = bytearray(self.ata_cnt * 512)
            self.ata_pos = 0
            self.ata_drq = True
            self.ata_write = True
        elif cmd == 0xE7:                                # FLUSH CACHE
            self.ata_drq = False
            self.ata_write = False

    def ata_commit(self):
        off = self.ata_lba * 512
        self.img[off:off + len(self.ata_buf)] = self.ata_buf
        self.ata_drq = False
        self.ata_write = False
        self.ata_master = 1

    # ---------------- P16: AHCI emulation ----------------
    def _ahci_init_regs(self):
        r = self.ahci_regs

        def put(off, val, size=4):
            for i in range(size):
                r[off + i] = (val >> (8 * i)) & 0xFF

        put(0x00, 0x0F000001)        # CAP: 2 ports (CAP[4:0]=1)
        put(0x04, 0x80000000)        # GHC: AE
        put(0x0C, 0x00000003)        # PI: ports 0 and 1
        put(0x10, 0x00010300)        # VS
        for p in (0, 1):
            port = 0x100 + p * 0x80
            put(port + 0x24, 0x00000101)   # PxSIG: SATA
            put(port + 0x28, 0x00000123)   # PxSSTS: present, DET=3
            put(port + 0x20, 0x00000050)   # PxTFD: ready

    def _get(self, off, size):
        v = 0
        for i in range(size):
            v |= self.ahci_regs[off + i] << (8 * i)
        return v

    def _put(self, off, size, val):
        for i in range(size):
            self.ahci_regs[off + i] = (val >> (8 * i)) & 0xFF
        try:
            self.mu.mem_write(self.ahci_base + off, bytes(self.ahci_regs[off:off + size]))
        except Exception:
            pass

    def _ahci_sync_all(self):
        try:
            self.mu.mem_write(self.ahci_base, bytes(self.ahci_regs))
        except Exception:
            pass

    def _ahci_img(self, port):
        return self.img if port == 0 else self.img2

    def _identify(self, port):
        d = bytearray(512)

        def w(i, v):
            d[i * 2] = v & 0xFF
            d[i * 2 + 1] = (v >> 8) & 0xFF

        w(0, 0x0040)
        w(1, 0x3FFF)
        w(3, 16)
        w(6, 63)
        model = (b"UMDos Virtual SATA" if port == 0 else b"UMDos Virtual SATA B").ljust(40)
        for i in range(20):
            w(27 + i, (model[i * 2] << 8) | model[i * 2 + 1])
        w(49, 0x2F00)
        sec = len(self._ahci_img(port)) // 512
        w(60, sec & 0xFFFF)
        w(61, (sec >> 16) & 0xFFFF)
        w(100, sec & 0xFFFF)
        w(101, (sec >> 16) & 0xFFFF)
        w(102, 0)
        w(103, 0)
        return bytes(d)

    def _ahci_exec(self, port):
        """AHCI 1.3：32B 命令头 -> 命令表(CFIS@0, PRDT@0x80, DBC/I@+0x0C)。"""
        base = 0x100 + port * 0x80
        clb = self._get(base, 4) | (self._get(base + 4, 4) << 32)
        if not clb:
            return
        slot = bytes(self.mu.mem_read(clb, 32))
        if len(slot) < 32:
            return
        opts = int.from_bytes(slot[0:4], "little")
        prdtl = (opts >> 16) & 0xFFFF
        ctba = int.from_bytes(slot[8:16], "little")
        if not ctba:
            return
        cfis = bytes(self.mu.mem_read(ctba, 64))
        if len(cfis) < 16:
            return
        cmd = cfis[2]
        lba = (cfis[4] | (cfis[5] << 8) | (cfis[6] << 16) |
               (cfis[8] << 24) | (cfis[9] << 32))
        count = cfis[12] | (cfis[13] << 8)
        if count == 0:
            count = 1
        dba = 0
        n = count * 512
        if prdtl:
            prdt = bytes(self.mu.mem_read(ctba + 0x80, 16))
            if len(prdt) >= 16:
                dba = int.from_bytes(prdt[0:8], "little")
                dbc = int.from_bytes(prdt[12:16], "little") & 0x3FFFFF
                n = dbc + 1 if dbc else n
        img = self._ahci_img(port)
        cap = len(img) // 512
        if (cmd in (0x25, 0x35) and (lba >= cap or lba + count > cap)) or dba == 0:
            self._put(base + 0x10, 4, 0x40000000)   # PxIS.TFES
            self._put(base + 0x20, 4, 0x441)        # PxTFD ERR
            self._put(base + 0x38, 4, 0)            # PxCI clear
            return
        if cmd == 0xEC:
            self.mu.mem_write(dba, self._identify(port))
        elif cmd == 0x25:
            data = bytes(img[lba * 512:lba * 512 + min(n, cap * 512 - lba * 512)])
            if data:
                self.mu.mem_write(dba, data)
        elif cmd == 0x35:
            data = bytes(self.mu.mem_read(dba, min(n, cap * 512 - lba * 512)))
            img[lba * 512:lba * 512 + len(data)] = data
        self._put(base + 0x10, 4, 0x1)              # PxIS: D2H FIS
        self._put(base + 0x20, 4, 0x50)             # PxTFD ready
        self._put(base + 0x38, 4, 0)                # PxCI clear

    def on_ahci_read(self, mu, access, addr, size, value, ud):
        off = addr - self.ahci_base
        if off < 0 or off + size > len(self.ahci_regs):
            return 0
        v = self._get(off, size)
        # 自愈：CPU 写入可能在 hook 之后才提交，读时把模型值写回映射内存
        try:
            mu.mem_write(addr, bytes(self.ahci_regs[off:off + size]))
        except Exception:
            pass
        return v

    def on_ahci_write(self, mu, access, addr, size, value, ud):
        off = addr - self.ahci_base
        self._put(off, size, value)
        if off == 0x04 and (value & 1):
            self._put(0x04, 4, self._get(0x04, 4) & ~1)     # HR self-clear
        for p in (0, 1):
            base = 0x100 + p * 0x80
            if off == base + 0x38 and (value & 1):
                try:
                    self._ahci_exec(p)
                except Exception:
                    self._put(base + 0x10, 4, 0x40000000)
                    self._put(base + 0x38, 4, 0)
            elif off == base + 0x10:                        # PxIS write-1-clear
                self._put(base + 0x10, 4, self._get(base + 0x10, 4) & ~value)
            elif off == base + 0x2C:                        # PxSCTL: ignore reset
                self._put(base + 0x2C, 4, value & ~0xF)
            elif off == base + 0x18:                        # PxCMD
                v = value & 0x1F                            # 只保留 ST/FRE 等
                if v & 0x10: v |= 0x4000                    # FRE=1 时 FR=1
                self._put(base + 0x18, 4, v)
                self._put(base + 0x18, 4, v)

    def _pci_cfg(self):
        addr = self.pci_addr
        bus = (addr >> 16) & 0xFF
        dev = (addr >> 11) & 0x1F
        func = (addr >> 8) & 0x07
        off = addr & 0xFC
        if (bus, dev, func) != (0, 0, 0):
            return 0xFFFFFFFF
        regs = {
            0x00: 0x29228086,       # vendor 0x8086 device 0x2922
            0x04: 0x00000000,
            0x08: 0x01060100,       # class 01 / subclass 06 / prog-if 01
            0x24: 0xFE000000,       # BAR5
            0x3C: 0x0000000B,
        }
        return regs.get(off, 0)

    def on_in(self, mu, port, size, ud):
        if port == 0xCFC:
            return self._pci_cfg()
        if port == 0xCF8:
            return self.pci_addr
        if port == 0x1F0:
            if self.ata_pos + 2 <= len(self.ata_buf):
                w = self.ata_buf[self.ata_pos] | (self.ata_buf[self.ata_pos + 1] << 8)
                self.ata_pos += 2
                if self.ata_pos >= len(self.ata_buf):
                    self.ata_drq = False
                return w
            return 0
        if port in (0x1F7, 0x3F6):
            return 0x40 | (0x08 if self.ata_drq else 0x00)
        if port == 0x1F1:
            return 0
        if port == 0x64:
            if not self.queue:
                return 0
            return 0x01 | (0x20 if self.queue[0][0] == 'mouse' else 0)
        if port == 0x60:
            if not self.queue:
                return 0
            return self.queue.pop(0)[1]
        if port == 0x71:
            idx = self.cmos_idx
            if idx == 0x00:
                v = self.vsec
                self.vsec = (self.vsec + 1) % 60
                return ((v // 10) << 4) | (v % 10)
            if idx == 0x02:
                return 0x34
            if idx == 0x04:
                return 0x12
            if idx == 0x0A:
                return 0
            if idx == 0x0B:
                return 0x02
            return 0
        return 0xFF

    def on_out(self, mu, port, size, value, ud):
        if port == 0xCF8:
            self.pci_addr = value
            return
        if port == 0xCFC:
            return
        # P14：观察关机/复位端口（测试用）
        if port in (0x604, 0xB004) and value == 0x2000:
            self.powered_off = True
        if port == 0x64 and value == 0xFE:
            self.rebooted = True
        if port == 0xCF9:
            self.rebooted = True
        if port == 0x3F8:
            self.serial += chr(value & 0xFF)
            return
        if port == 0x1F6:
            self.ata_master = 0 if (value & 0x10) else 1
            self.ata_lba = (self.ata_lba & 0x00FFFFFF) | ((value & 0x0F) << 24)
        elif port == 0x1F2:
            self.ata_cnt = (value & 0xFF) or 256
        elif port == 0x1F3:
            self.ata_lba = (self.ata_lba & 0xFFFF00) | (value & 0xFF)
        elif port == 0x1F4:
            self.ata_lba = (self.ata_lba & 0xFF00FF) | ((value & 0xFF) << 8)
        elif port == 0x1F5:
            self.ata_lba = (self.ata_lba & 0x00FFFF) | ((value & 0xFF) << 16)
        elif port == 0x1F7:
            self.ata_command(value)
        elif port == 0x1F0:
            if self.ata_write and self.ata_pos < len(self.ata_buf):
                self.ata_buf[self.ata_pos] = value & 0xFF
                if size >= 2:
                    self.ata_buf[self.ata_pos + 1] = (value >> 8) & 0xFF
                self.ata_pos += size
                if self.ata_pos >= len(self.ata_buf):
                    self.ata_commit()
        if port == 0x70:
            self.cmos_idx = value & 0x7F
        if port == 0xE9:
            self.log.append(value)
            raise Marker(value)

    # ---- 输入 ----
    EXT = {'up': 0x48, 'down': 0x50, 'left': 0x4B, 'right': 0x4D,
           'home': 0x47, 'end': 0x4F, 'delete': 0x53, 'pgup': 0x49, 'pgdn': 0x51}

    def ctrl_key(self, ch):
        code = SC[ch]
        self.queue.append(('kbd', 0x1D))
        self.queue.append(('kbd', code))
        self.queue.append(('kbd', code | 0x80))
        self.queue.append(('kbd', 0x9D))

    def shift_key(self, code):
        self.queue.append(('kbd', 0x2A))
        self.queue.append(('kbd', code))
        self.queue.append(('kbd', code | 0x80))
        self.queue.append(('kbd', 0xAA))

    def ctrl_ext(self, code):
        self.queue.append(('kbd', 0x1D))
        self.queue.append(('kbd', 0xE0))
        self.queue.append(('kbd', code))
        self.queue.append(('kbd', 0xE0))
        self.queue.append(('kbd', code | 0x80))
        self.queue.append(('kbd', 0x9D))

    def fkey(self, n):
        code = 0x3B + (n - 1)
        self.queue.append(('kbd', code))
        self.queue.append(('kbd', code | 0x80))

    def key(self, name):
        code = self.EXT[name]
        self.queue.append(('kbd', 0xE0))
        self.queue.append(('kbd', code))
        self.queue.append(('kbd', 0xE0))
        self.queue.append(('kbd', code | 0x80))

    SHIFT = {'!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7',
             '*': '8', '(': '9', ')': '0', '_': '-', '+': '=', '{': '[', '}': ']',
             '|': '\\', ':': ';', '"': "'", '<': ',', '>': '.', '?': '/', '~': ''}

    def type_text(self, text):
        for ch in text:
            shift = False
            if ch in self.SHIFT:
                base = self.SHIFT[ch]
                shift = True
            elif ch.isupper():
                base = ch.lower()
                shift = True
            else:
                base = ch
            code = SC.get(base)
            if code is None:
                continue
            if shift:
                self.queue.append(('kbd', 0x2A))
                self.queue.append(('kbd', code))
                self.queue.append(('kbd', code | 0x80))
                self.queue.append(('kbd', 0xAA))
            else:
                self.queue.append(('kbd', code))
                self.queue.append(('kbd', code | 0x80))

    def move_by(self, dx, dy, buttons=0):
        """dx,dy 是屏幕坐标增量（dy 向下为正）；buttons=1 表示按住左键拖动"""
        pdy = -dy
        while dx or pdy:
            sx = max(-127, min(127, dx))
            sy = max(-127, min(127, pdy))
            dx -= sx
            pdy -= sy
            flags = 0x08 | (buttons & 1) | (0x10 if sx < 0 else 0) | (0x20 if sy < 0 else 0)
            self.queue.append(('mouse', flags))
            self.queue.append(('mouse', sx & 0xFF))
            self.queue.append(('mouse', sy & 0xFF))

    def press(self):
        self.queue.append(('mouse', 0x09))
        self.queue.append(('mouse', 0))
        self.queue.append(('mouse', 0))

    def release(self):
        self.queue.append(('mouse', 0x08))
        self.queue.append(('mouse', 0))
        self.queue.append(('mouse', 0))

    def drag_by(self, dx, dy):
        self.press()
        for _ in range(3):
            self.move_by(dx // 3, dy // 3, buttons=1)
        self.release()

    def click(self):
        self.queue.append(('mouse', 0x09))
        self.queue.append(('mouse', 0))
        self.queue.append(('mouse', 0))
        self.queue.append(('mouse', 0x08))
        self.queue.append(('mouse', 0))
        self.queue.append(('mouse', 0))

    # ---- 运行 ----
    def settle(self, chunk=4_000_000, extra=8_000_000):
        """把排队的输入消化完，并让最后一次重绘画完"""
        for _ in range(400):
            self.run(chunk)
            if not self.queue:
                break
        self.run(extra)

    def run(self, budget=150_000_000):
        rip = self.mu.reg_read(UC_X86_REG_RIP)
        try:
            self.mu.emu_start(rip, 0, count=budget)
            return None
        except Marker as m:
            return m.args[0]
        except UcError as e:
            r = self.mu.reg_read(UC_X86_REG_RIP)
            print("   UcError", e, "rip=0x%X" % r,
                  "bytes=" + bytes(self.mu.mem_read(r, 12)).hex())
            raise

    def shot(self, path):
        stride = self.w
        raw = bytes(self.mu.mem_read(self.fb, stride * self.h * 4))
        arr = np.frombuffer(raw, np.uint8).reshape(self.h, stride, 4)
        img = arr[:, :, 2::-1]
        Image.fromarray(img).save(path)

    def run_until(self, wanted, budget=150_000_000, tries=400):
        for _ in range(tries):
            code = self.run(budget)
            if code is None:
                return None
            if code in wanted:
                return code
        return None


# ============================================================================
# 高层 UI 驱动：绝对坐标 + 每步断言
# ============================================================================
class UIFlow:
    def __init__(self, k):
        self.k = k
        self.mark_pos = len(k.log)
        self.shots = SHOT_INFO
        self.sym = load_elf_symbols(os.path.join(BIN, "kernel.elf"))
        for name in ("cur_x", "cur_y", "nz", "wins", "irq_seen"):
            if name not in self.sym:
                raise UIFlowError("bin/kernel.elf lacks symbol %r; cannot assert UI state" % name)
        self.cur_x_addr = self.sym["cur_x"][0]
        self.cur_y_addr = self.sym["cur_y"][0]
        self.nz_addr = self.sym["nz"][0]
        self.wins_addr = self.sym["wins"][0]
        self.irq_seen_addr = self.sym["irq_seen"][0]
        self.ebuf_addr = self.sym["ebuf"][0] if "ebuf" in self.sym else None
        self.drag_addr = self.sym["drag_win"][0] if "drag_win" in self.sym else None
        self.wfocus_addr = self.sym["wfocus"][0] if "wfocus" in self.sym else None
        self.win_size = self.sym["wins"][1] // MAX_WIN if self.sym["wins"][1] else WIN_STRUCT_SIZE
        if self.win_size < WIN_STRUCT_SIZE:
            raise UIFlowError("unexpected uwnd size %d" % self.win_size)
        gx, gy = self.cursor()
        if (gx, gy) != CURSOR_START:
            raise UIFlowError(
                "kernel symbol/model mismatch: cur_x/cur_y=(%d,%d), expected %s; "
                "bin/kernel.elf must match the kernel inside the boot image"
                % (gx, gy, CURSOR_START))
        if self.nz() != 0:
            raise UIFlowError("desktop should start with nz=0, got %d" % self.nz())
        self.cx, self.cy = gx, gy
        print("  [INIT] cursor=(%d,%d) nz=0 irq_seen=%d (kernel.elf symbols OK)"
              % (gx, gy, self.irq_seen()))

    # ---- 客户机状态 ----
    def rd32(self, addr):
        return struct.unpack("<I", bytes(self.k.mu.mem_read(addr, 4)))[0]

    def wr32(self, addr, value):
        self.k.mu.mem_write(addr, struct.pack("<I", value & 0xFFFFFFFF))

    def cursor(self):
        return self.rd32(self.cur_x_addr), self.rd32(self.cur_y_addr)

    def nz(self):
        return self.rd32(self.nz_addr)

    def wfocus(self):
        return self.rd32(self.wfocus_addr) if self.wfocus_addr else None

    def drag_win(self):
        return self.rd32(self.drag_addr) if self.drag_addr else None

    def irq_seen(self):
        return self.rd32(self.irq_seen_addr)

    def win(self, idx):
        raw = bytes(self.k.mu.mem_read(self.wins_addr + idx * self.win_size,
                                       self.win_size))
        open_, typ, x, y, w, h, dir_, sel = struct.unpack_from("<IIiiiiIi", raw, 0)
        name = raw[32:72].split(b"\0")[0].decode("ascii", "replace")
        length = struct.unpack_from("<I", raw, 72)[0] if len(raw) >= 76 else 0
        return dict(open=open_, type=typ, x=x, y=y, w=w, h=h, dir=dir_,
                    sel=sel, name=name, len=length)

    def ebuf(self, idx):
        if self.ebuf_addr is None:
            return None
        raw = bytes(self.k.mu.mem_read(self.ebuf_addr + idx * EBUF_SLOT, EBUF_SLOT))
        return raw.split(b"\0")[0].decode("ascii", "replace")

    # ---- marker 断言 ----
    def take_markers(self):
        new = self.k.log[self.mark_pos:]
        self.mark_pos = len(self.k.log)
        return new

    def expect(self, desc, *wanted, absent=()):
        new = self.take_markers()
        missing = [c for c in wanted if c not in new]
        bad = [c for c in absent if c in new]
        if missing or bad:
            raise UIFlowError(
                "%s: marker missing=%s forbidden=%s; observed=%s (expect %s)"
                % (desc, [hex(c) for c in missing], [hex(c) for c in bad],
                   [hex(c) for c in new], [hex(c) for c in wanted]))
        shown = ", ".join("0x%02X" % c for c in new) if new else "(none)"
        extra = ""
        if wanted:
            extra = " expected=" + ",".join("0x%02X" % c for c in wanted)
        print("  [OK] %-46s markers: %s%s" % (desc, shown, extra))
        return new

    # ---- 输入泵：在限定预算内把队列消化完；有 wanted 时等 marker 出现 ----
    def pump(self, want=(), chunk=2_000_000, extra=None, max_chunks=120):
        if extra is None:
            extra = 1_000_000 if want else 6_000_000
        start = len(self.k.log)
        empty = 0
        for _ in range(max_chunks):
            self.k.run(chunk)
            got = self.k.log[start:]
            if not self.k.queue:
                if want:
                    if all(c in got for c in want):
                        self.k.run(extra)
                        return
                    empty += 1
                    if empty >= 3:
                        raise UIFlowError(
                            "marker(s) %s not seen after input drained; markers=%s"
                            % ([hex(c) for c in want], [hex(c) for c in got]))
                else:
                    self.k.run(extra)
                    return
        raise UIFlowError("input queue not drained: queue=%r markers=%s rip=%#x"
                          % (self.k.queue, [hex(c) for c in self.k.log[start:]],
                             self.k.mu.reg_read(UC_X86_REG_RIP)))

    def rearm_keyboard(self):
        """清 input.c::irq_seen，恢复键盘轮询回退（Unicorn 无 IRQ1 模型）。

        内核一旦收到鼠标包（ms_push）会把 irq_seen 置 1，之后 input_poll 的
        键盘轮询分支（input.c:269 `if (!irq_seen)`）被永久跳过。真实硬件走
        IRQ1 不会遇到这个问题；Unicorn 既没有 IRQ1 模型，其 iretq 在无特权级
        切换时也会错误地弹出 SS/RSP，无法用 deliver_int(0x21) 返回。因此测试
        工具在发送键盘前清掉该标志，等价于“尚未收到任何 IRQ”的轮询环境。
        """
        if self.k.queue:
            raise UIFlowError("keyboard input queued while mouse bytes still pending")
        self.wr32(self.irq_seen_addr, 0)

    def keys(self, text, want=()):
        self.rearm_keyboard()
        self.k.type_text(text)
        self.pump(want=want)

    def ctrl(self, ch, want=()):
        self.rearm_keyboard()
        self.k.ctrl_key(ch)
        self.pump(want=want)

    # ---- 绝对坐标 ----
    def move_to(self, x, y):
        if not (0 <= x <= CURSOR_MAX_X and 0 <= y <= CURSOR_MAX_Y):
            raise UIFlowError("target (%d,%d) outside kernel cursor clamp 0..%d,0..%d"
                              % (x, y, CURSOR_MAX_X, CURSOR_MAX_Y))
        dx, dy = x - self.cx, y - self.cy
        self.k.move_by(dx, dy)
        self.pump()
        gx, gy = self.cursor()
        if (gx, gy) != (x, y):
            raise UIFlowError(
                "absolute move failed: requested (%d,%d), from (%d,%d) delta=(%d,%d), "
                "guest cursor=(%d,%d) (silently clamped?)"
                % (x, y, self.cx, self.cy, dx, dy, gx, gy))
        print("  [MOVE] (%3d,%3d) -> (%3d,%3d)  delta=(%+4d,%+4d)  guest=(%d,%d) [OK]"
              % (self.cx, self.cy, x, y, dx, dy, gx, gy))
        self.cx, self.cy = gx, gy

    def click(self, want=()):
        self.k.click()
        self.pump(want=want)

    def drag(self, dx, dy, want=(0x3C,)):
        sx, sy = self.cx, self.cy
        self.k.drag_by(dx, dy)
        self.pump(want=want)
        gx, gy = self.cursor()
        if (gx, gy) != (sx + dx, sy + dy):
            raise UIFlowError("drag moved cursor to (%d,%d), expected (%d,%d)"
                              % (gx, gy, sx + dx, sy + dy))
        self.cx, self.cy = gx, gy
        print("  [MOVE] (%3d,%3d) -> (%3d,%3d)  drag=(%+d,%+d)  guest=(%d,%d) [OK]"
              % (sx, sy, gx, gy, dx, dy, gx, gy))

    # ---- 状态断言 ----
    def check_win(self, idx, **kw):
        st = self.win(idx)
        for key, want in kw.items():
            got = st.get(key)
            if got != want:
                raise UIFlowError("win%d.%s=%r, expected %r (full state %r)"
                                  % (idx, key, got, want, st))
        print("  [OK] win%d %s" % (idx, ", ".join("%s=%s" % (k, v) for k, v in kw.items())))
        return st

    def check_cursor(self, x, y):
        gx, gy = self.cursor()
        if (gx, gy) != (x, y):
            raise UIFlowError("cursor=(%d,%d), expected (%d,%d)" % (gx, gy, x, y))
        print("  [OK] cursor=(%d,%d)" % (gx, gy))

    def check_shot(self, tag):
        if tag not in self.shots:
            raise UIFlowError("screenshot %s was not saved" % tag)
        path, digest, size = self.shots[tag]
        if not os.path.exists(path):
            raise UIFlowError("screenshot missing: %s" % path)
        print("  [OK] shot %-22s sha256=%s" % (tag, digest[:16]))

    def assert_shots_differ(self, tag1, tag2):
        h1 = self.shots[tag1][1]
        h2 = self.shots[tag2][1]
        if h1 == h2:
            raise UIFlowError("screenshots %s and %s have identical SHA256 %s"
                              % (tag1, tag2, h1))
        diff = pixel_diff(tag1, tag2)
        if diff <= 0:
            raise UIFlowError("screenshots %s and %s differ in hash but not pixels "
                              "(diff=%d)" % (tag1, tag2, diff))
        print("  [OK] %-20s != %-20s  pixel_diff=%d" % (tag1, tag2, diff))


# ---------------------------------------------------------------------------
# 失败诊断
# ---------------------------------------------------------------------------
def dump_diagnostics(k, flow=None):
    print("\n---- DIAGNOSTICS ----")
    if k is None:
        print("  kernel object was never created")
        return
    try:
        print("  screen=%dx%d markers=%s" % (k.w, k.h, [hex(x) for x in k.log[-20:]]))
        print("  pending_input_bytes=%d queue_head=%r" % (len(k.queue), k.queue[:12]))
        print("  serial_tail=%r" % k.serial[-400:].replace("\r\n", " | "))
        print("  rip=%#x rsp=%#x" % (k.mu.reg_read(UC_X86_REG_RIP),
                                     k.mu.reg_read(UC_X86_REG_RSP)))
    except Exception as e:
        print("  kernel state unreadable:", e)
    if flow is not None:
        try:
            print("  cursor=%s tracked=(%d,%d) nz=%d wfocus=%s drag_win=%s irq_seen=%d"
                  % (flow.cursor(), flow.cx, flow.cy, flow.nz(), flow.wfocus(),
                     flow.drag_win(), flow.irq_seen()))
            for i in range(MAX_WIN):
                print("  win%d=%r" % (i, flow.win(i)))
        except Exception as e:
            print("  UI state unreadable:", e)
    if SHOT_INFO:
        print("  screenshots:")
        for tag, (path, digest, size) in SHOT_INFO.items():
            print("    %-22s %s %s" % (tag, digest, path))


# ---------------------------------------------------------------------------
# 主流程
# ---------------------------------------------------------------------------
def main():
    t0 = time.time()
    k = None
    flow = None
    step_no = [0]

    def step(title):
        step_no[0] += 1
        print("\n[STEP %d] %s" % (step_no[0], title))

    try:
        # ------------------------------------------------------------------
        # 1) 16 位启动链 -> 64 位内核
        # ------------------------------------------------------------------
        step("boot: floppy boot -> loader -> head -> 64-bit kernel")
        m = Machine(edd=False, drive=0x00)
        m.cmos = {0x00: 0x56, 0x02: 0x34, 0x04: 0x12, 0x0A: 0x00, 0x0B: 0x02}
        m.cmos_idx = 0
        long64, _ = list_addr(os.path.join(BIN, "head.lst"),
                              lambda s: "long64:" in s, 0x9000)
        chain = m.run_until(long64)
        if chain != "ok":
            raise UIFlowError("16-bit boot chain returned %r, expected 'ok'" % (chain,))
        print("  [OK] 16-bit chain reached long mode at 0x%X" % long64)
        mem = bytes(m.mu.mem_read(0, 0x100000))
        k = Kernel(mem, fb_base=m.fb, w=m.xres, h=m.yres)
        if (k.w, k.h) != (SCREEN_W, SCREEN_H):
            raise UIFlowError("kernel screen is %dx%d, UI constants assume %dx%d"
                              % (k.w, k.h, SCREEN_W, SCREEN_H))
        k.mu.reg_write(UC_X86_REG_RIP, long64)
        print("  [OK] screen=%dx%d (loader.asm best600)" % (k.w, k.h))

        # ------------------------------------------------------------------
        # 2) 启动画面 / 登录 / 桌面
        # ------------------------------------------------------------------
        step("splash -> login -> desktop; assert markers 0x10 / 0x14 / 0x20 / 0x30")
        code = k.run_until({0x10})
        if code != 0x10:
            raise UIFlowError("splash marker 0x10 not reached (got %r)" % (code,))
        k.run(2_000_000)
        save_shot(k, "k1-splash")
        print("  [OK] marker 0x10 (%s)" % MARK_SRC[0x10])
        code = k.run_until({0x14})
        if code != 0x14:
            raise UIFlowError("splash-done marker 0x14 not reached (got %r)" % (code,))
        for c in (0x11, 0x12, 0x13):
            if c not in k.log:
                raise UIFlowError("splash step marker 0x%02X missing" % c)
        print("  [OK] marker 0x14 (%s); splash steps 0x11/0x12/0x13 seen" % MARK_SRC[0x14])
        code = k.run_until({0x20})
        if code != 0x20:
            raise UIFlowError("login marker 0x20 not reached (got %r)" % (code,))
        k.run(1_000_000)
        save_shot(k, "k2-login")
        print("  [OK] marker 0x20 (%s)" % MARK_SRC[0x20])

        k.type_text("user")
        k.type_text("\t")
        k.type_text("umdos")
        k.type_text("\r")
        code = k.run_until({0x30})
        if code != 0x30:
            raise UIFlowError("desktop marker 0x30 not reached (login failed?) got %r"
                              % (code,))
        k.run(1_000_000)
        save_shot(k, "k3-desktop")
        print("  [OK] marker 0x30 (%s)" % MARK_SRC[0x30])
        if "[kernel] login ok" not in k.serial:
            raise UIFlowError("serial log lacks '[kernel] login ok': %r"
                              % k.serial[-400:])

        # ------------------------------------------------------------------
        # 3) UI 流程
        # ------------------------------------------------------------------
        flow = UIFlow(k)

        step("absolute move to My Computer and click -> File Manager (0x31)")
        flow.move_to(*PC_ICON_CLICK)
        flow.click(want=(0x31,))
        flow.expect("click My Computer", 0x31)
        flow.check_win(0, open=1, type=WT_FM, x=FM_FIRST_POS[0], y=FM_FIRST_POS[1],
                       w=FM_W, h=FM_H)
        if flow.nz() != 1:
            raise UIFlowError("expected 1 open window, nz=%d" % flow.nz())
        save_shot(k, "k4-files")

        step("click MOTD.TXT row (row 1, y=%d) -> selection/preview (0x33)" % MOTD_ROW_Y)
        flow.move_to(LIST_X, MOTD_ROW_Y)
        flow.click(want=(0x33,))
        flow.expect("select MOTD.TXT", 0x33)
        flow.check_win(0, sel=MOTD_ROW)
        save_shot(k, "k5-preview")

        step("double-click MOTD.TXT -> editor window (0x34)")
        orig_entry, orig_data = fs_read_file(k.img, "MOTD.TXT")
        if orig_entry is None:
            raise UIFlowError("MOTD.TXT not found in the disk image")
        flow.click(want=(0x34,))
        flow.expect("open editor", 0x34)
        if flow.nz() != 2:
            raise UIFlowError("expected editor + FM (nz=2), got nz=%d" % flow.nz())
        flow.check_win(1, open=1, type=WT_ED, x=ED_POS[0], y=ED_POS[1],
                       w=ED_W, h=ED_H, name="MOTD.TXT")
        win_ed = flow.win(1)
        if win_ed["len"] != orig_entry["size"]:
            raise UIFlowError("editor buffer len=%d, expected file size %d"
                              % (win_ed["len"], orig_entry["size"]))
        save_shot(k, "k6-editor")

        step("type edit text into the editor (state assertion, no DBG marker)")
        edit = " [emu_ui ok]"
        flow.keys(edit)
        flow.expect("type into editor")
        win_ed = flow.win(1)
        if win_ed["len"] != orig_entry["size"] + len(edit):
            raise UIFlowError("editor len=%d, expected %d"
                              % (win_ed["len"], orig_entry["size"] + len(edit)))
        buf = flow.ebuf(1)
        if buf is None or not buf.endswith(edit):
            raise UIFlowError("editor buffer does not end with %r: %r"
                              % (edit, (buf or "")[-60:]))
        print("  [OK] editor buffer len=%d ends with %r" % (win_ed["len"], edit))
        save_shot(k, "k7-editor-typed")

        step("Ctrl+S probe (not bound in ui.c:1808/1810) then save via Esc (0x35)")
        flow.ctrl("s")
        ctrl_markers = flow.take_markers()
        saved_by_ctrl = 0x35 in ctrl_markers
        if saved_by_ctrl:
            print("  [OK] Ctrl+S saved the file in this kernel revision")
        else:
            print("  [NOTE] Ctrl+S is NOT bound by this kernel (save is Esc at "
                  "ui.c:1808); markers=%s. Falling back to Esc."
                  % ([hex(c) for c in ctrl_markers] or "none"))
            if flow.nz() != 2:
                raise UIFlowError("Ctrl+S closed/changed the editor unexpectedly: nz=%d"
                                  % flow.nz())
        if not saved_by_ctrl:
            flow.keys("\x1b", want=(0x35,))
            flow.expect("save with Esc", 0x35)
        if flow.nz() != 1:
            raise UIFlowError("editor should be closed after save, nz=%d" % flow.nz())
        entry, data = fs_read_file(k.img, "MOTD.TXT")
        if entry is None:
            raise UIFlowError("MOTD.TXT missing after save")
        want_data = orig_data + edit.encode("ascii")
        if data != want_data:
            raise UIFlowError(
                "on-disk MOTD.TXT mismatch: size %d (want %d), tail=%r"
                % (len(data), len(want_data), data[-40:]))
        print("  [OK] on-disk MOTD.TXT size=%d (was %d), content suffix=%r"
              % (len(data), len(orig_data), data[-len(edit):]))
        save_shot(k, "k8-saved")

        step("select DOCS row (row %d, y=%d) -> 0x33" % (DOCS_ROW, DOCS_ROW_Y))
        flow.move_to(LIST_X, DOCS_ROW_Y)
        flow.click(want=(0x33,))
        flow.expect("select DOCS", 0x33)
        flow.check_win(0, sel=DOCS_ROW)
        save_shot(k, "k9-docs-selected")

        docs = next((e for e in fs_entries(k.img) if e["name"] == "DOCS"), None)
        if docs is None:
            raise UIFlowError("DOCS directory missing from disk image")
        step("double-click DOCS -> enter subdirectory (0x3A)")
        flow.click(want=(0x3A,))
        flow.expect("enter DOCS", 0x3A)
        flow.check_win(0, dir=docs["index"], sel=-1)
        if flow.nz() != 1:
            raise UIFlowError("unexpected window count after entering DOCS: nz=%d" % flow.nz())
        save_shot(k, "k10-subdir")

        step("Backspace -> up to root (0x3B)")
        flow.keys("\b", want=(0x3B,))
        flow.expect("back to root", 0x3B)
        flow.check_win(0, dir=ROOT_DIR, sel=-1)
        save_shot(k, "k11-back")

        step("click My Computer again -> second File Manager window (0x31)")
        flow.move_to(*PC_ICON_CLICK)
        flow.click(want=(0x31,))
        flow.expect("second File Manager", 0x31)
        if flow.nz() != 2:
            raise UIFlowError("expected 2 open windows, nz=%d" % flow.nz())
        flow.check_win(1, open=1, type=WT_FM, x=FM_SECOND_POS[0], y=FM_SECOND_POS[1],
                       w=FM_W, h=FM_H, dir=ROOT_DIR, sel=-1)
        save_shot(k, "k12-two-windows")

        step("drag top window by title bar -> 0x3F/0x3D/0x3C; verify window geometry")
        flow.move_to(*DRAG_START)
        st = flow.win(1)
        if not (st["x"] <= DRAG_START[0] < st["x"] + st["w"] - 40 and
                st["y"] <= DRAG_START[1] < st["y"] + 42):
            raise UIFlowError("drag start %s is not in win1 title bar %r"
                              % (DRAG_START, st))
        flow.drag(150, 60, want=(0x3C,))
        drag_markers = flow.take_markers()
        if not drag_markers or drag_markers[0] != 0x3F:
            raise UIFlowError("drag should start with marker 0x3F, got %s"
                              % [hex(c) for c in drag_markers])
        if 0x3D not in drag_markers:
            raise UIFlowError("drag move marker 0x3D missing: %s"
                              % [hex(c) for c in drag_markers])
        if drag_markers[-1] != 0x3C:
            raise UIFlowError("drag should end with marker 0x3C, got %s"
                              % [hex(c) for c in drag_markers])
        print("  [OK] drag markers: %s" % ", ".join("0x%02X" % c for c in drag_markers))
        flow.check_win(1, x=FM_SECOND_POS[0] + 150, y=FM_SECOND_POS[1] + 60,
                       w=FM_W, h=FM_H, open=1, type=WT_FM)
        if flow.drag_win() != 0xFFFFFFFF:
            raise UIFlowError("drag_win should be -1 after release, got %d"
                              % flow.drag_win())
        print("  [OK] drag_win=-1")
        save_shot(k, "k13-drag")

        # ------------------------------------------------------------------
        # 4) 汇总断言
        # ------------------------------------------------------------------
        step("final assertions: required markers, screenshots, serial, disk")
        required = (0x31, 0x33, 0x34, 0x35, 0x3A, 0x3B, 0x3C, 0x3D, 0x3F)
        missing = [c for c in required if c not in k.log]
        if missing:
            raise UIFlowError("required markers missing from log: %s"
                              % [hex(c) for c in missing])
        print("  [OK] required markers present: %s"
              % ", ".join("0x%02X" % c for c in required))
        for needle in ("[kernel] init", "[kernel] login ok", "[kernel] login ok, desktop"):
            if needle not in k.serial:
                raise UIFlowError("serial log lacks %r" % needle)
        print("  [OK] serial log contains init/login/desktop")

        pairs = [
            ("k3-desktop", "k4-files"),
            ("k4-files", "k5-preview"),
            ("k5-preview", "k6-editor"),
            ("k6-editor", "k7-editor-typed"),
            ("k6-editor", "k8-saved"),
            ("k8-saved", "k9-docs-selected"),
            ("k9-docs-selected", "k10-subdir"),
            ("k10-subdir", "k11-back"),
            ("k11-back", "k12-two-windows"),
            ("k12-two-windows", "k13-drag"),
        ]
        print("\n  screenshot SHA256 uniqueness:")
        for a, b in pairs:
            flow.assert_shots_differ(a, b)

        print("\n== Screenshots (shots/) ==")
        for tag, (path, digest, size) in SHOT_INFO.items():
            print("  %-22s %4dx%-4d %s" % (tag + ".png", size[0], size[1], digest))
        print("\n== Markers (ui.c DBG) ==")
        for c in required:
            print("  0x%02X  %s" % (c, MARK_SRC.get(c, "?")))
        print("\n  on-disk MOTD.TXT: %d bytes, suffix=%r"
              % (len(want_data), want_data[-len(edit):]))
        print("  steps=%d elapsed=%.1fs" % (step_no[0], time.time() - t0))
        print("RESULT: PASS")
        return 0

    except Exception as e:
        print("\n[FAIL] %s: %s" % (type(e).__name__, e))
        if not isinstance(e, UIFlowError):
            traceback.print_exc()
        dump_diagnostics(k, flow)
        print("\nRESULT: FAIL")
        return 1


if __name__ == "__main__":
    sys.exit(main())
