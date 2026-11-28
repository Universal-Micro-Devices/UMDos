# UMDos 验证记录（v2.6.112-dev.17）

> 真机优先：QEMU 10.2.50 / VirtualBox 7.0.18。模拟器只作回归。

## 1. 启动（BIOS + UEFI）

| 项 | 结果 |
|---|---|
| floppy / BIOS | `[boot] ok → [loader] vbe ok → [head] long mode ok → [kernel] gfx ok → ring3 → login ready → login ok, desktop` ✓ |
| hdd / BIOS | 启动 → 登录 ✓ |
| ISO / BIOS | 启动 → 登录 → 桌面 ✓ |
| ISO / UEFI（OVMF） | `[efi] UMDos UEFI loader → ExitBootServices ok → [kernel] … → login ready`；RSDP `acpi: rsdp ok (efi)`，`shutdown` 触发 ACPI S5（QEMU exit 0）✓ |
| VirtualBox EFI + ISO | `--firmware efi`、VBoxVGA、512MB/32MB → login → desktop（1024×768）✓ |
| VirtualBox BIOS | floppy/HDD/ISO 三介质均到登录/桌面（A20 真检测、FS 装载后移、软盘仿真 CHS、批量 CHS 读；shots/vbox-desktop.png） |

## 2. CPU / 存储 / 输入 / 音频

| 项 | 证据 |
|---|---|
| SMP 2/4 | `smp: AP online idx=1`、`sched: cpu1 main task registered`、`kthreadAP cpu=1 running`、`2/2 (4/4) CPU online, per-cpu runqueue active` → `login ready` |
| AHCI 真盘 | `ahci: disk0 model="QEMU HARDDISK" sectors=131072`、`read ok`、`write/read ok`、`range check ok`、`/dev/ahci0` |
| 键盘 | QMP `sendkey` → `login ok as user` → `login ok, desktop` |
| 鼠标 | 分块移动光标 + 左键点击 My Computer → 文件管理器（debugcon 0x31，`shots/mouse16-click.png`） |
| AC'97 | `[audio] ac97 ready, 48kHz stereo`、`[audio] tone played`、`ring3: audio_write ok, 48000 bytes`；QEMU 录音峰值 10921、非零样本 65132 |
| 无音频回退 | `[audio] no AC'97 codec, silent fallback` + `login ready` |

## 3. 应用包（P20 CLI）

```
PS> pkg install HELLO.UMPKG
[pkg] install ok: hello -> /apps/hello
PS> pkg list
  hello v1.0.0 Hello UMPkg [HELLO.ELF] 3 files
PS> pkg run hello
[kernel] user: loaded ELF from VFS, bytes=13696
hello-pkg: resource README.TXT: Welcome to UMDos application packages.
[pkg] exit: hello code=0
```

开始菜单动态应用项尚未接入 UI（CLI 已可用）。

## 4. 桌面布局（Kali 风格）

- 左侧竖排 Dock：Files / Terminal / Editor / About + 运行窗口按钮（图标 + 标签）。
- 顶部状态栏：UMDos / Applications / Places / System + 网络/音量/电源状态 + 时钟。
- 蓝色渐变壁纸 + 斜纹纹理 + UMD 水印。
- 截图：`shots/desktop-dock.png`。

## 5. 版本一致（五处）

| 位置 | dev.17 | base | public |
|---|---|---|---|
| 镜像名 | `UMDos v2.6.112-dev.17.*` | `UMDos base v2.6.11.iso` | `UMDos public v2.6.112.iso` |
| 启动日志 | `[kernel] UMDos v2.6.112-dev.17 …` | `UMDos v2.6.11` | `UMDos v2.6.112` |
| 登录界面 | `UMDos v2.6.112-dev.17` | 同 VERSION | 同 VERSION |
| 桌面 About | `UMDos v2.6.112-dev.17` | 同 VERSION | 同 VERSION |
| /proc/version | `UMDos v2.6.112-dev.17` | `v2.6.11` | `v2.6.112` |

## 6. 最终拆分

| 项 | base | public |
|---|---|---|
| VERSION | `v2.6.11` | `v2.6.112` |
| installer/ | 无（构建检测到即失败） | 有 |
| 账号 | 仅 `administrator`（SHA3-256+盐，README 记录哈希/盐，不写明文） | `user` + `administrator`（安装时设置） |
| ISO | `UMDos base v2.6.11.iso`（BIOS+UEFI 混合） | `UMDos public v2.6.112.iso`（BIOS+UEFI 混合）+ 安装器 ISO |
| 登录验证 | `administrator` → 桌面 ✓ | `user` → 桌面 ✓ |
| UEFI 启动 | PASS | PASS |

## 7. 回归

`test_chain / p3p4 / p7p8 / p9p10 / p11p12 / p15p16 / persist / editor / edit2 / p13p14 / p21 / emu_ui / verify_iso` 全部 PASS；
`qemu_smoke --interactive`：media=3/3、interactive=1/1。

## 8. 已知限制

1. USB 仅 UHCI（USB 1.1）+ 一层 hub；无热插拔/描述符解析；xHCI/EHCI 未做。
2. VirtualBox BIOS/EFI 均可启动；VBox AHCI IDENTIFY 失败会回退 ATA PIO，不影响启动。
3. P20 开始菜单动态应用列表未接入 UI；安装器 UI（分区/格式化/账号/风险提示）未做。
4. 输入统一 8042 轮询，IRQ1/IRQ12 未启用。
5. QEMU 高负载下 VBE 偶发失败（loader 已加 5 次重试）。
