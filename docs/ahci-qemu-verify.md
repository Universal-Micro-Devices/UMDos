# AHCI 真机（QEMU AHCI + SATA）验证与修复（dev.17）

本文记录在真实 QEMU `ahci` 控制器 + `ide-hd` SATA 盘上打通读/写的过程、证据与遗留项。
相关代码：`src/kernel/ahci.c`、`src/kernel/pci.c`、`src/loader.asm`。

## 1. 根因：16 秒内既没 login 也没有 AHCI 日志

不是 AHCI 驱动挂死，而是**启动链在 loader 的 VBE 阶段就失败**：

```
[boot] ok
[loader] VBE: no linear framebuffer
```

触发条件：只要挂上 SATA 盘（`-device ide-hd,...bus=ahci0.0`）就必现；不挂盘则正常。

* `loader.asm` 的 `disk_init` 用 `int 13h AH=08h` 取软盘几何。SeaBIOS 的这条路径在
  有 AHCI 盘时不保留 `ES`。
* 紧接着 `vbe_init` 用 `ES:DI` 调 `int 10h AX=4F00h`，`ES` 已被污染 → VBE 控制器信息
  写到了错误的段，`vbe_block` 仍是 `VBE2` + 全 0 → 模式表指针变成 `0:0` → 扫不到
  合法模式 → 打印 “no linear framebuffer” 并 `hlt`，**根本到不了内核**。
* 这与驱动超时无关；`ahci:*` 日志自然一条都不会出现。

修复（`src/loader.asm` `vbe_init`）：

```asm
    xor ax, ax
    mov ds, ax
    mov es, ax
    ...
    cmp ax, 0x004F
    jne .fail
    mov eax, [vbe_block]      ; 信息块必须真的被写过（VESA；模拟器桩为 VBE2）
    cmp eax, 'VESA'
    je .vbe_sig_ok
    cmp eax, 'VBE2'
    jne .fail
.vbe_sig_ok:
```

## 2. 驱动本身的 6 个结构性错误（QEMU 上必挂）

| # | 位置 | 旧实现 | 正确做法（AHCI 1.3 / QEMU `ahci-internal.h`） |
|---|---|---|---|
| 1 | 命令头 | CTBA 写在 `0x00`，PRDTL 写在 `0x08` | `0x00`=opts：CFL[4:0]、W[6]、**PRDTL[31:16]**；`0x04`=PRDBC；`0x08`=CTBA(64 位) |
| 2 | 完成判断 | 轮询 `PxIS & 0x8`（SDBS，仅 NCQ 用） | 轮询 **PxCI bit0 清零**；D2H 完成位是 `PxIS bit0` |
| 3 | PRDT | DBC/I 写在条目 `0x08` | `0x00` DBA(8B)、`0x08` reserved、**`0x0C` DBC[21:0] + I[31]**（QEMU `AHCI_SG` / Linux `ahci_sg` 一致） |
| 4 | 端口签名 | HBA 复位后立刻读 `PxSIG` | QEMU/Linux 要求先设 `PxFB` 并置 `PxCMD.FRE=1`，QEMU 在此时回写首个 D2H FIS 并把 `PxSIG` 置 0x101；否则一直是 0xFFFFFFFF |
| 5 | 引擎启动 | 一次写 `ST|FRE` | 先 `ST=0`（等 CR=0）→ `FRE=0`（等 FR=0）→ 编程 CLB/FB → `FRE=1`（等 FR=1）→ `ST=1` |
| 6 | 错误位 | 只当 `0x8` 是完成，从不检查错误 | `PxIS.TFES=bit30`（OFS=24, INFS=26, IFS=27, HBDS=28, HBFS=29）；再查 `PxTFD.ERR` |

附带修复：

* 空端口（`PxSSTS.DET=0`）不再做 COMRESET/2M 轮询 → SATA 启动从 19.2s 降到 **4.2s**；
* `FLUSH CACHE EXT(0xEA)` 按**无数据命令**处理（PRDTL=0）；
* DMA < 4KB 走 4KB 对齐 bounce，避免非对齐 PRDT；
* `pci_find_ahci` 增加 prog-if 0x00 兼容回退；`pci_dev_t` 增加 class/sub/prog_if 便于串口诊断；
* 端口 COMRESET、`PxSIG=0xFFFFFFFF` 时二次取签名、命令失败端口复位后重试一次；
* 自检改为：读 LBA0 两次比对 + 非 0xFF 校验 + 盘尾扇区写读回环（先备份、验证后写回）+ flush + 越界错误恢复。

## 3. 复现命令

```powershell
# 64MB raw SATA 盘
$disk = 'E:\OSworkdata\_work\ahci2\shots\ahci\sata.img'
$fs = [System.IO.File]::Open($disk, 'Create'); $fs.SetLength(64MB); $fs.Close()

D:\QUEM\qemu\qemu-system-x86_64.exe -m 512M -display none -monitor none -no-reboot `
  -serial file:E:\OSworkdata\_work\ahci2\shots\ahci\new3.txt `
  -drive format=raw,file="E:\OSworkdata\_work\ahci2\UMDos v2.6.112-dev.17 floppy.img",if=floppy `
  -boot a `
  -device ahci,id=ahci0 `
  -drive id=d0,file=$disk,if=none,format=raw `
  -device ide-hd,drive=d0,bus=ahci0.0
```

或直接用新加的探针（会刷新软盘镜像、按需播种/校验磁盘、抓完整串口）：

```powershell
python tools/ahci_probe.py --label new3 --sata --fresh --seed --budget 20
```

## 4. 串口证据（原始日志 `shots/ahci/new3.txt`）

```
[kernel] ahci: pci 0:4.0 vid=0x8086 did=0x2922 class=0x10601 bar5=0xFEBF1000
[kernel] ahci: cap=0xC0141F05 vs=0x10000 pi=0x3F
[kernel] ahci: port0 ssts=0x113 sig=0x101
[kernel] ahci: disk0 model="QEMU HARDDISK" sectors=131072 serial="QM00005"
[kernel] ahci: port1 no device
...
[kernel] ahci: disk0 model="QEMU HARDDISK" sectors=131072
[kernel] ahci: disk0 read ok (lba0 boot sig)
[kernel] ahci: disk0 write/read ok (lba 131071)
[kernel] ahci: cmd error is=0x40000000 tfd=0x441        <- 故意越界，期望 TFES
[kernel] ahci: port reset (cmd error 0x25)
[kernel] ahci: cmd error is=0x40000000 tfd=0x441
[kernel] ahci: disk0 range check ok
[kernel] ahci: disk0 recheck ok
[kernel] dev: registered serial/kbd/mouse/ahci0/ata
```

`--seed` 先往 LBA0 写 `UMDOS AHCI TEST` + 0x55AA、盘尾写已知 pattern；宿主侧事后校验：

```
LBA0 magic: OK (first bytes b'UMDOS AHCI TEST\x00')
tail sector restored to seed: OK
```

→ 说明 IDENTIFY/READ 真把 512 字节搬到内存，WRITE 真写进了 QEMU 的 raw 镜像，且写回环后恢复了原内容。

双盘（`ahci0.0` + `ahci0.1`）：`disk0 sectors=131072 (QM00005)`、`disk1 sectors=65536 (QM00007)`，
两块盘都 `read ok` / `write/read ok` / `range check ok` / `recheck ok`，
`dev: registered serial/kbd/mouse/ahci0/ahci1/ata`（`shots/ahci/two.txt`）。

q35：

* `-M q35` + 盘：`pci 0:3.0 ... bar5=0xFEBD5000`，`disk0 ... read ok`（`q35sata.txt`）；
* `-M q35 -cdrom`（只有 ATAPI）：`port2 ssts=0x113 sig=0xEB140101 (ATAPI, skipped)`，
  随后 `not found, ATA PIO fallback`，login ready（`q35atapi.txt`）——原场景未被破坏。

## 5. 回归

| 场景 | 结果 |
|---|---|
| 无 SATA 软盘启动 | `login ready` 4.1s；`[kernel] ahci: controller not found (PCI 01/06/01)` + `not found, ATA PIO fallback`；`/dev/ata` 注册；UMDFS 挂载/回写正常 |
| 有 SATA 软盘启动 | `login ready` 4.1–4.2s；`/dev/ahci0`(+`ahci1`) 注册；UMDFS 仍挂载 |
| HDD 引导（`-boot c`） | `login ready` 3.1s |
| CD 引导（`-boot d`） | `login ready` 4.1s |
| `python tools/test_chain.py`（unicorn） | **PASS**（含 splash/login/desktop 标记、错误密码拒绝） |
| QEMU `-d int`/debugcon | 不需要；串口已足够。诊断阶段用 QMP `info pci`/`xp` 定位过 VBE 失败 |

启动耗时：loader 的 `splash_seconds=3`，其余约 1s；**16s 超时其实是被 VBE 失败卡死**，
修复后 20s 预算非常充裕，建议探针默认 20–25s。

## 6. 未解决 / 注意

1. **unicorn 的 P16 AHCI mock 与真实 AHCI 布局不一致**：`tools/emu_ui.py::_ahci_exec` 仍按
   旧驱动（CTBA 在命令头 0x00、DBC 在 CT+0x08、完成位 PxIS=0x8）读取；本机 unicorn 下
   从 hook 里 `mem_write` 回写 MMIO 也不生效。因此 `tools/test_p15p16.py` 目前 FAIL，
   需要把 mock 更新到 AHCI 1.3 布局后才能继续用（`test_chain.py` 不依赖它，已 PASS）。
2. 仍是轮询，不开 IRQ/NCQ（本轮不要求）；单命令 ≤255 扇区。
3. 只支持 32 位 BAR5 / 4GB 以下 ABAR（内核恒等映射 0–4GB）；64 位 BAR 会明确报错退出。
4. 写读回环会临时改写盘尾扇区并恢复（先备份）；若盘尾扇区本身是用户数据，仍建议只在测试盘上跑。
5. `kernel.bin` 161596 / 163840 字节，余量约 2.2KB；后续再加功能需先扩 `KERNEL_SECTORS`。
