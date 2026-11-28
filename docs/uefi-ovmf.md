# UMDos UEFI (OVMF) 启动说明

本文件记录 P13 UEFI 路径在 OVMF + QEMU 下的实测构建、启动方法与证据。
**结论：ISO 在 OVMF 下可以执行 `\EFI\BOOT\BOOTX64.EFI`，加载并跳转内核，
内核串口输出 `[kernel] gfx ok` 并一路初始化到登录界面（1024x768 帧缓冲）。**

## 1. 根因：不是 ISO 的问题，是 loader 本身不可运行

OVMF 日志其实一直显示它在找我们的 EFI 应用：

```
PartitionDxe: El Torito standard found on handle 0xE5EF398.
FSOpen: Open '\EFI\BOOT\BOOTX64.EFI' Success
Loading driver at 0x0000E16E000 EntryPoint=0x0000E16F000 bootx64.efi
Image Return Status = Success
```

即 El Torito 的 UEFI 段（catalog LBA 25，条目 0x88/0xEF，镜像 LBA 746、2880 扇区）
和 FAT12 ESP 都是正确的，`bootx64.efi` 被加载并调用；它立刻返回 0，所以 BdsDxe
回落到 `UiApp`，串口里看不到任何 `[efi]`。原 `efi/efi_loader.c` 的缺陷：

1. `efi_simple_text_out` 错误地带了 24 字节 `EFI_TABLE_HEADER`，`output_string`
   实际读到偏移 32 而不是 8 → 判定为 NULL，**所有 ConOut 输出都是空操作**；
2. `LocateProtocol` 调用多传了一个 BootServices 指针（规范是
   `(Protocol, Registration, Interface)`），GOP 永远取不到；
3. BootServices 表项索引错位：AllocatePages 用了 2（表头 CRC 槽）、
   GetMemoryMap 用了 4（RestoreTPL）；正确的是 5 / 7（ExitBootServices 29、
   LocateProtocol 40 恰好是对的）；
4. 申请低端内存时 `AllocatePages` 的 Type 写了 0（AllocateAnyPages），
   不是 2（AllocateAddress），固定地址根本没申请到；
5. UMDFS 镜像拷到 0x40000，但内核 `storage_init()` 固定从 **0x80000** 挂载；
6. 没有直接串口输出，也没有把 UEFI 内存图转换成内核认识的 E820；
7. 内联汇编 `or $0x80000001, %rax` 立即数越界（改走 rdx）。

修复后的 loader 全部使用 UEFI 2.10 规范布局（并对关键偏移做 `_Static_assert`），
直接写 COM1 输出进度，不依赖固件 ConOut 是否接串口。

## 2. 改动文件

| 文件 | 改动 |
| --- | --- |
| `efi/efi_loader.c` | 重写（结构体布局、BootServices 表项、GOP/串口/E820/ExitBootServices/跳转内核、PS/2 重新使能） |
| `build.py` | 新增 `--efi-only` 快速迭代入口（只重建 EFI + FAT ESP + ISO） |

`efi/mkfat.py`、`efi/gen_embed.py`、El Torito 构造（`build.py:build_iso`）和内核都
**没有改动**；ISO 的 UEFI 段沿用原来的写法即可，OVMF 能识别。

完整 diff 见 `_scratch/diffs/efi_loader.diff` 与 `_scratch/diffs/build_py.diff`。

## 3. 构建

```bat
cd E:\OSworkdata\_work\uefi
C:\Users\Administrator\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe build.py
```

产物：

- `efi\bootx64.efi`：PE32+ (x86-64, subsystem 10)，约 296 KB（内嵌 160KB 内核 + 128KB UMDFS）；
- `efi\efi.img`：1.44MB FAT12，内含 `\EFI\BOOT\BOOTX64.EFI`；
- `UMDos v2.6.112-dev.16.iso`：BIOS（软盘仿真）+ UEFI（platform 0xEF，no-emulation）双启动。

只改 EFI/ISO 时可跳过内核编译（需已有 `bin\kernel.bin`、`bin\fs.img`）：

```bat
python build.py --efi-only
```

## 4. OVMF 固件：4MB 合并镜像

QEMU 的 `edk2-x86_64-code.fd` 是 4MB FD 的上半部（3653632 字节），
下半部是变量区（`edk2-i386-vars.fd`，540672 字节，架构无关）。
按“vars + code”拼成 4MB 后作为单块 pflash 使用（也可拆成两块 pflash）：

```powershell
$vars = [IO.File]::ReadAllBytes("D:\QUEM\qemu\share\edk2-i386-vars.fd")
$code = [IO.File]::ReadAllBytes("D:\QUEM\qemu\share\edk2-x86_64-code.fd")
$buf  = New-Object byte[] 4194304
[Array]::Copy($vars, 0, $buf, 0, $vars.Length)
[Array]::Copy($code, 0, $buf, $vars.Length, $code.Length)
[IO.File]::WriteAllBytes("E:\OSworkdata\_work\uefi\_scratch\OVMF-4MB.fd", $buf)
```

## 5. 启动命令

```bat
D:\QUEM\qemu\qemu-system-x86_64.exe ^
  -m 256M -machine q35 -cpu qemu64 -accel tcg ^
  -drive if=pflash,format=raw,file=E:\OSworkdata\_work\uefi\_scratch\OVMF-4MB.fd ^
  -cdrom "E:\OSworkdata\_work\uefi\UMDos v2.6.112-dev.16.iso" ^
  -vga std -display none ^
  -serial file:E:\OSworkdata\_work\uefi\_scratch\logs\uefi-serial.log ^
  -debugcon file:E:\OSworkdata\_work\uefi\_scratch\logs\uefi-debug.log ^
  -global isa-debugcon.iobase=0x402 ^
  -net none -no-reboot
```

注意：

- 若用两块 pflash，顺序必须是 **vars 在前（可写）、code 在后（可只读）**：
  `-drive if=pflash,format=raw,file=OVMF_VARS.fd`
  `-drive if=pflash,format=raw,readonly=on,file=D:\QUEM\qemu\share\edk2-x86_64-code.fd`；
- `-serial file:` 同时收固件 `Print()` 输出和内核串口；
- `-debugcon file:` 收 OVMF 的 DEBUG 日志（`FSOpen`/`Loading driver` 等）；
- 想复现截图/自动登录，可直接用 `_scratch/qemu_boot.py`：
  `python _scratch\qemu_boot.py --uefi --tag demo --login-at 28 --seconds 34`
  （内部就是上面的命令 + monitor TCP 做 `screendump`/`sendkey`）。

## 6. 实测串口日志（`_scratch/logs/uefi-clean-serial.log`）

```
BdsDxe: loading Boot0001 "UEFI QEMU DVD-ROM QM00005 " from PciRoot(0x0)/Pci(0x1F,0x2)/Sata(0x2,0xFFFF,0x0)
BdsDxe: starting Boot0001 "UEFI QEMU DVD-ROM QM00005 " from PciRoot(0x0)/Pci(0x1F,0x2)/Sata(0x2,0xFFFF,0x0)
[efi] UMDos UEFI loader (P13) start
[efi] GOP current: 0500x0320 fmt=1 fb=80000000 size=003E8000
[efi] GOP SetMode(07) -> status 0000000000000000
[efi] GOP mode: 0400x0300 stride=0400 bytes=00300000
[efi] framebuffer base: 0x80000000
[efi] GOP ready, loading kernel ...
[efi] AllocatePages(0x1000..0x80000, 7F pages) -> status 0000000000000000 addr=0x00001000
[efi] kernel -> 0x10000 (28000 bytes)
[efi] identity page tables ready (0x1000..0x6FFF)
[efi] umdfs -> 0x80000 (20000 bytes)
[efi] bootinfo magic @0x7000 = 0x31444D55
[efi] exiting boot services, jump kernel @0x10000
[efi] e820: 0B ranges, usable 214580 KiB
[efi] ExitBootServices ok, jumping to kernel @0x10000
[efi] ps2 keyboard: cmd=0x67 enable-scan ack=0xFA
[kernel] gfx ok
[kernel] gdt: rebuilt, tss loaded (user 0x18/0x20)
...
[kernel] mem: e820 entries=11 frames=32768 free=28296 heap=0x100000 (1024 KiB)
...
ring3: hello from user mode
...
[kernel] init: gfx/input/idt/irq/mem/task/user ok
[kernel] splash start
[kernel] login ready (auth: /config/auth)
```

OVMF 侧证据（`_scratch/logs/uefi-clean-debug.log`）：

```
PartitionDxe: El Torito standard found on handle 0xE5EF398.
FSOpen: Open '\EFI\BOOT\BOOTX64.EFI' Success
Loading driver at 0x0000E16E000 EntryPoint=0x0000E16F000 bootx64.efi
```

内核在 GOP 上实际画出的登录界面：`_scratch/shots/uefi-clean-login.png`（1024x768）。

## 7. 实现要点

- **GOP**：`LocateProtocol(GOP GUID)` 取当前模式，优先切 1024x768（其次 800x600），
  优先 BGRx 像素格式；把 base/宽/高/stride/32bpp 写进 0x7000 的 bootinfo。
- **固定低内存**：`AllocatePages(AllocateAddress=2, EfiLoaderData, ...)` 申请
  0x1000..0x80000（页表/bootinfo/内核/栈），失败时退到 0x1000..0x90000 并继续。
- **镜像布局**：内核 160KB → 0x10000，UMDFS 128KB → 0x80000（与 `loader.asm` 完全一致）。
- **页表**：0x1000 PML4 / 0x2000 PDPT / 0x3000..0x6FFF 四个 PD，2MB 大页恒等映射 0..4GB，
  与 `head.asm` 相同。
- **E820**：在 `ExitBootServices` 前用 `GetMemoryMap` 取出 UEFI 内存图，把
  `EfiConventionalMemory` 合并成最多 32 条 E820 放到 0x7100，bootinfo 的
  `memmap_addr/count` 指过去（内核因此看到 11 段、209MB 可用，而不是“无 E820 的 16MB”）。
- **跳转**：`ExitBootServices` 成功后关中断，重新使能 PS/2 键盘，然后
  CR3/CR4.PAE/EFER.LME/CR0.PG 就位，`RDI=0x7000`、`RSP=0x90000`，跳 0x10000。
  内核 `start.asm` 自己会把栈切到 0x7F000 并清 .bss。

## 8. 回归结果

| 测试 | 结果 |
| --- | --- |
| `python tools/verify_iso.py` | 全部通过（BIOS 启动项/镜像/根目录/EFI.IMG 均在） |
| `python tools/test_chain.py` | `RESULT: PASS`（floppy/hdd/cd-rom 三路径 + 登录桌面 + 错误密码拒绝） |
| `python tools/test_p13p14.py` | `RESULT: PASS`（PE32+、ISO UEFI 段、ACPI/关机/重启） |
| SeaBIOS 真机启动（QEMU） | `[boot] ok → [loader] → [head] → [kernel] gfx ok ... login ready` |
| OVMF 真机启动（QEMU） | 上述 UEFI 串口日志，登录界面已渲染 |

## 9. 已知限制 / 后续建议

1. **键盘登录在 QEMU 10.2.50 上不工作（UEFI 和 SeaBIOS 都一样）**：
   `sendkey` 已确认能到固件（SeaBIOS 启动菜单能被 ESC 打开），但内核启动后
   8042 输出缓冲被一个“命令字节响应/鼠标 ACK”占住，内核 `input.c` 的
   `irq_seen` 被一次伪 IRQ1 置位后轮询回退关闭，按键进不来。这是内核输入路径
   与 QEMU 8042 模型的老问题，不是 UEFI 加载器引入的（BIOS 路径同样复现），
   需要单独修（建议：内核 input 初始化时清空 8042、显式使能扫描、或在
   `mouse_init` 后 drain 掉多余 ACK）。因此 UEFI 目前到“登录界面”为止，
   桌面需要该输入修复（或真键盘/不同 QEMU 版本）才能进入。
2. **ACPI**：OVMF 的 RSDP 不在 0xE0000..0xFFFFF 传统搜索区，内核 `acpi_init()`
   打印 `rsdp not found (PIC fallback stays)` 后继续；如需 ACPI 关机/多核，
   后续可由 loader 通过 EFI Configuration Table 找到 RSDP 并传给内核
   （需要给 bootinfo 加字段）。
3. **AHCI**：q35 的 SATA 控制器在真机路径下未被内核识别（BIOS 路径同样打印
   `ahci: not found, ATA PIO fallback`），UMDFS 走内嵌镜像挂载，不影响启动。
4. 目前 UEFI 路径不再需要 ISO 里的 `EFI.IMG` 才能工作（内核/FS 内嵌），
   但保留它是为了 ISO 结构完整和符合 UEFI 规范。
