# P20 回归记录

环境：

* 构建：`python build.py`（Zig/clang freestanding，NASM）
* 模拟器回归：Unicorn（`tools/emu*.py`）
* 真机：QEMU `D:\QUEM\qemu\qemu-system-x86_64.EXE`（10.2.50），
  `-m 512M`，软盘/IDE 硬盘/ISO 三种介质

## 1. 构建与可复现性

连续两次 `python build.py`，产物 SHA256 一致：

| 产物 | SHA256（前 16 位） |
|---|---|
| `UMDos v2.6.112-dev.17 floppy.img` | `614CD2B558BB16E5` |
| `UMDos v2.6.112-dev.17 hdd.img` | `EA769934C37FC8D9` |
| `UMDos v2.6.112-dev.17.iso` | `89406660BF835F57` |
| `efi/bootx64.efi` | `A6594747F436A121` |
| `efi/efi.img` | `43993E17B244B4E5` |

内核：`kernel.bin 178284 / 204800 bytes`（`KERNEL_SECTORS 400`），
ELF 转换后 `bss_end=0x40531`，低于 FS 装载地址 `0x80000`。

## 2. 结果汇总

| 命令 | 结果 | 说明 |
|---|---|---|
| `python tools/test_chain.py` | PASS | 软盘/硬盘/ISO 三级启动链、登录、错误密码 |
| `python tools/test_p3p4.py` | PASS | IRQ/IDT、panic、E820/分页、登录桌面 |
| `python tools/test_p7p8.py` | PASS | VFS/设备/UMDFS 挂载、用户态 syscall |
| `python tools/test_p9p10.py` | PASS | 校验和/日志/write_at、/proc、登录桌面 |
| `python tools/test_p11p12.py` | PASS | shell/锁屏/限速/管理员权限 18 项 |
| `python tools/test_p13p14.py` | PASS | ACPI FADT/MADT、关机/重启、二次登录 |
| `python tools/test_p15p16.py` | PASS | AHCI 端口复位/读写、SMP 自检 |
| `python tools/emu_ui.py` | PASS | 13 步 UI 流程，13 张截图 |
| `python tools/test_persist.py` | PASS | 写回落盘后重启仍在（含 `HELLO.UMPKG`） |
| `python tools/test_editor.py` | PASS | Home/Delete/End/行结构 |
| `python tools/test_edit2.py` | PASS | 查找替换/全选/缩进/重命名 |
| `python tools/verify_iso.py` | PASS | ISO9660 + El Torito + UEFI 段 |
| `python tools/test_p20.py` | PASS | `.umpkg` 安装/依赖检查/2 应用列表/`pkg run`/菜单点击/卸载 |
| `python tools/qemu_pkg_accept.py` | PASS 11/11 | 真 QEMU 安装/菜单/点击启动/卸载 |
| `python tools/qemu_smoke.py --interactive --all-interactive` | PASS | 软盘/硬盘/ISO 交互登录 3/3 |
| OVMF 4MB + ISO（手工命令） | PASS | `[efi] kernel -> 0x10000 (32000 bytes)` → `[kernel] login ready`，串口存档 `shots/p20-uefi-serial.txt` |

### 2.1 失效的旧脚本（与 P20 无关）

| 命令 | 现象 | 原因 |
|---|---|---|
| `python tools/test_all.py` | `FileNotFoundError: bin/firstmain.lst` | 该脚本面向早期 `firstmain` 16 位阶段；当前构建链是 `boot→loader→head`，`build.py` 不再生成 `firstmain.lst`。当前链由 `test_chain.py` 覆盖。 |
| `python tools/test_mouse.py` | `not found in bin/head.lst: mouse_isr` | 早期 16 位 head 鼠标实现；P17 已改为 8042 轮询、head 不再包含鼠标代码。当前鼠标/点击由 `emu_ui.py` 与 `qemu_pkg_accept.py` 覆盖。 |

以上两个失败在本次改动前即存在（缺少对应旧阶段符号/产物），不是 P20 引入的回归；
本次未修改这两个历史脚本。

## 3. QEMU 真机验收

`python tools/qemu_pkg_accept.py` 复制 HDD 镜像后运行，11/11 检查通过：

* F10 终端 `pkg install hello.umpkg` → `saved to disk`
* `pkg list` 显示 `hello v1.0.0`、3 files/14556 bytes
* 重复安装、坏包、卸载不存在均给出错误
* 开始菜单 Programs 动态显示 `hello(1.0.0)`（`APP.MANIFEST`）
* 点击应用后串口：
  `[kernel] user: loaded ELF from VFS, bytes=13416`
  `hello-pkg: started from .umpkg (dynamic ELF load)`
  `hello-pkg: resource README.TXT: Welcome to UMDos application packages.`
  `[pkg] exit: hello code=0`
* `pkg remove hello` 后 `pkg list` 为空

串口全文：`shots/p20-qemu-serial.txt`；截图：`shots/p20-qemu-*.png`
（install/list/start-menu/programs/app/remove/login/desktop）。

## 4. 测试工具调整

`tools/qemu_smoke.py` 的串口启动预算默认值 9s → 12s。原因：P20 内核从
160KB 增至 200KB，QEMU 软盘启动到登录约 8.7–10.7s，9s 预算处于临界抖动
（曾在无并行负载时 8.7s 通过，并行时 10s+ 超时）。硬盘 2.8s、ISO 10.7s 不变。
