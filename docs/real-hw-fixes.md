# 真机（QEMU）启动修复记录（v2.6.112-dev.16）

> 背景：v2.6.112-dev.1 ~ dev.15 的所有"全部 PASS"都来自自研 unicorn 模拟器。
> 该模拟器缺少 GDT/IDT/PIC/TSS 模型、软盘 EDD 被"补"成可用、系统调用走 C 直调，
> 掩盖了一批只有真机才暴露的问题。本版在真实 QEMU 10.2.50 上复现并修复。

## 1. 修复清单

| # | 现象（真机） | 根因 | 修复 |
|---|---|---|---|
| 1 | 软盘启动 `[loader] disk read error` | SeaBIOS 软盘不支持 INT 13h AH=42h（EDD）；CHS 回退代码 `mov ax,0x0201` 把算好的 CH 覆盖成 0 | `boot.asm`/`loader.asm` 的 `read_chs` 重写：先存 C/H/S 到变量、再按 AH=02h 设置寄存器，每扇区重试 3 次 + 复位 |
| 2 | 同上 | stage1 跳 loader 时 DL 已被 INT 13h 破坏 | stage1 跳转前 `mov dl,[drive_num]` |
| 3 | HDD 镜像构建断言失败（分区表区被占） | boot.asm 增长超出 446 字节 | 删除 `disk_init`（硬编码 18/2 几何）、缩短消息，恢复 ≤446 字节 |
| 4 | 用户态入口 #PF err=0x5（U/S 违规） | vmm_map_page 的 PML4/PDPT/PD 中间层只设 P|W（`|3`），无 U 位 | 中间层改 `|7`（P|W|U） |
| 5 | ring3 执行到垃圾指令 | ELF 多个 PT_LOAD 段共享同一页时，加载器重复 `vmm_map_page`，后段把代码页换成空页 | 已映射页跳过；新页清零；自检增加"入口字节与 ELF 一致"检查 |
| 6 | ring3 #GP（movdqa） | 用户 `_start` 假定"被 call 进入"，内核按 ABI 给 16 字节对齐 RSP，`push rbp` 后 RBP 未对齐 | `_start` 改 naked：`xor rbp; and rsp,-16; call main` |
| 7 | 系统调用后 #PF at RIP=-1 | TSS.rsp0 与内核主栈同为 0x90000，中断帧覆盖内核栈 | 内核主栈移到 0x7F000；TSS.rsp0 指向独立 16KB .bss 中断栈 |
| 8 | 系统调用号/参数全是垃圾 | isr_common 保存寄存器顺序与 `syscall_dispatch` 的 `regs[]` 索引相反（regs[0] 实际是 r15） | 倒序入栈（最后 rax），出栈顺序对应调整 |
| 9 | `SYS_exit` 后跳到字符串（0x4646...） | 编译器把 `user_enter()`（noreturn）尾调用优化，栈上没有返回地址，`user_leave_to_kernel` ret 到旧栈内容 | 用户入口用内联 asm `call user_enter`，强制真实调用 |
| 10 | 启动画面停留 60s | loader 写死 splash_seconds=60 | 改为 3 秒 |
| 11 | QEMU 下分辨率 1440×900 | VBE 只按"800×600 否则第一个 32bpp"选 | 优先 800×600 → 1024×768 → 第一个 32bpp |
| 12 | 桌面上鼠标完全不动 | 从未初始化 PS/2 鼠标（8042 A8 / 命令字节 IRQ12 / 0xF4） | `input.c` 增加 `mouse_init()`；IRQ12 已能收到 ACK（0xFA）；移动数据仍在排查（子代理） |

## 2. 真机验证结果（QEMU 10.2.50）

* 软盘镜像：启动 → ring3 用户程序（`ring3: hello from user mode` 等 4 行）→ splash → 登录（键盘输入 `user`/`umdos`）→ 桌面 ✓
* HDD 镜像：同上，到 `[kernel] login ready` ✓
* ISO（BIOS 引导）：同上 ✓
* 用户程序 syscall：write/getpid/malloc/exit 全部正确（`syscalls=6`）✓

截图：`shots/qemu-login.png`、`shots/qemu-desktop.png`。

## 2.1 可复现构建（本轮新增）

* sgen.py：随机盐改为确定性派生 sha256("umdos-dev-salt:" + VERSION + ":" + 账户)，AUTH 格式不变。
* 	ools/reprobuild.py：固定 pycdlib 的 ISO 时间戳为 2026-01-01T00:00:00Z（可用 SOURCE_DATE_EPOCH 覆盖）。
* uild.py：EFI 链接加 -s -Wl,/Brepro，消除随机 PDB GUID/PE 时间戳。
* 连续两次构建的 floppy/hdd/ISO 与 installer ISO 哈希完全一致（详见 README）。
* 	ools/qemu_smoke.py：新增真机冒烟（floppy/hdd/ISO → login ready，无 PANIC）。

## 3. 已知问题

1. **鼠标**：已通过 8042 轮询在真机验证可用（HMP mouse_move 后光标移动 ~(400,200)，截图 shots/poll-after.png）；顺带修复了光标残影（9×15 保存区 + 桌面入口重置）。
2. **UEFI（OVMF）已修复**：原 loader 的 UEFI 结构/表项索引有误；重写后 OVMF 执行 BOOTX64.EFI → ExitBootServices → 内核登录/桌面（1024×768）。剩余：RSDP 未从 EFI 配置表传入（ACPI 走 PIC 回退）；q35 AHCI 未识别。
3. BIOS 路径 QEMU 下为 1440×900（固件未提供 800×600×32）；UEFI 路径为 1024×768；UI 自适应。
4. Xbox 不是 x86 PC 平台（不同 CPU/GPU/BIOS），本镜像无法在其上启动；虚拟机请使用 **BIOS/Legacy** 模式。

## 3.1 测试资产修复

* 	ools/emu_ui.py 重写：绝对坐标 + 每步 DBG marker 断言 + 窗口/编辑器/磁盘内容断言 + 截图差异断言；
  失败路径已验证会 RESULT: FAIL（不再假绿）。13 步流程 PASS（约 11s）。
* 	ools/qemu_smoke.py：三介质真机冒烟（login ready/无 PANIC）。
* 	ools/reprobuild.py：ISO 时间戳固定，配合确定性盐实现可复现构建。

## 4. 流程改进

* 每个版本必须包含一次真实 QEMU 冒烟测试（软盘 + HDD + ISO），串口日志存档。
* 已新增 	ools/qemu_smoke.py：自动启动三种介质并检查 login ready/无 PANIC（可扩展交互登录）。
* unicorn 测试保留为快速回归，但不再作为"真机可启动"的唯一依据。
