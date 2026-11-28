# UMDos 路线图执行状态（v2.6.112-dev.17 开发中）

> 依据 `使用多agen.docx`：A 部分 P1–P12（base），B 部分 P13–P17、P19–P22（public），P18 不做。
> 当前版本 dev.17 正在补齐 P17/P19/P20/P21/P22 与最终发布拆分。

## A 部分（P1–P12）

| P | 内容 | 状态 |
|---|---|---|
| P1 | 架构审计 + 安装引导骨架 | ✅（docs/audit.md, installer/） |
| P2 | 启动链职责清理 | ✅（boot/loader/head 串口日志） |
| P3 | IDT/异常/IRQ | ✅ |
| P4 | 物理内存/分页/堆 | ✅ |
| P5 | 多任务/系统调用/ring3 | ✅（真机 ring3 已验证） |
| P6 | ELF64 + 最小 libc | ✅ |
| P7 | VFS + 持久化 UMDFS | ✅ |
| P8 | 设备模型 | ✅ |
| P9 | 图形合成/窗口 | ✅ |
| P10 | 桌面 Shell | ✅（800×600 经典 UI；登录/关于版本一致性待 P19 收口） |
| P11 | 终端/Shell/应用 | ✅ |
| P12 | 安全多用户 | ✅（SHA3 盐哈希、限速、锁屏） |

## B 部分（P13–P17、P19–P22）

| P | 内容 | 状态 |
|---|---|---|
| P13 | UEFI 与 Legacy 并存 | ✅（OVMF 实测到桌面；混合 ISO） |
| P14 | ACPI/APIC/电源管理 | ✅（UEFI RSDP 传入；S5 实测） |
| P15 | SMP 多核启动 | 🔄 子代理（QEMU -smp 2 AP 启动/每 CPU 队列） |
| P16 | AHCI 替代 ATA PIO | ✅（多盘/错误恢复）+ 🔄 真实 SATA 盘验证子代理 |
| P17 | USB HID 键鼠 | 🔄 子代理（xHCI/EHCI + HID boot 协议） |
| P19 | /proc 与版本一致 | 🔄 子代理（/proc/*、五处版本一致） |
| P20 | 应用包 .umpkg + pkg | 🔄 子代理 |
| P21 | AC'97/HDA 音频 + WAV | 🔄 子代理 |
| P22 | CI/测试矩阵/文档 | 🟡 已有 qemu_smoke/uefi_smoke/emu_ui 断言；待 docs/test-matrix.md |

## 最终发布（拆分规则）

| 项 | 规则 |
|---|---|
| base | `releases/v2.6.11/`：P1–P12，**无 installer/**（构建时检测到 installer/ 必须失败），仅 administrator（密码只存 SHA3+盐，盐见 `releases/v2.6.11/release_auth.txt`，不写明文） |
| public | `releases/v2.6.112/`：P13–P17、P19–P22，含安装引导 |
| 镜像 | 两个 ISO 均为 Legacy BIOS + UEFI 混合；`UMDos base v2.6.11.iso`、`UMDos public v2.6.112.iso` |
| 版本一致 | 镜像名、启动日志、登录界面、桌面“关于”、/proc/version 五处一致 |
| 源码 | 两个独立完整快照，不共享源码树 |

## 当前已知限制

1. 真机测试以 QEMU 10.2.50 为主；VirtualBox 需另测。
2. 输入统一走 8042 轮询（IRQ1/IRQ12 未启用）。
3. UEFI 的 S5 通过 shell `shutdown` 触发；QMP `system_powerdown`（SCI 电源按钮）未处理。
4. q35 的 ATAPI 光驱不被 AHCI 驱动识别（ATA PIO 回退）。
