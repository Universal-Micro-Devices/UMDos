# UMDos 测试矩阵（v2.6.112-dev.17）

> 所有真机项以 QEMU 10.2.50 / VirtualBox 7.0.18 为准；模拟器项仅作回归，不作为"真机可启动"证据。

## 1. 启动链

| 项 | 命令 | 期望 | 状态 |
|---|---|---|---|
| 软盘 BIOS | `qemu-system-x86_64 -m 512M -drive format=raw,file="UMDos v2.6.112-dev.17 floppy.img",if=floppy -boot a -serial stdio` | `[boot] ok → [loader] vbe ok → [head] long mode ok → [kernel] ... → login ready` | PASS |
| HDD BIOS | 同上 `hdd.img,if=ide -boot c` | 同上 | PASS |
| ISO BIOS | `-cdrom "UMDos v2.6.112-dev.17.iso" -boot d` | 同上 | PASS |
| ISO UEFI | `python tools/uefi_smoke.py --login`（自动拼 OVMF 4MB + q35） | `[efi] ... ExitBootServices ok → [kernel] login ready` | PASS |
| 多核 | 加 `-smp 2`（或 4） | `smp: AP online idx=1` + `kthreadAP cpu=1 running` + `login ready` | PASS（-smp 2/4） |
| VirtualBox EFI | `--firmware efi` + ISO + VBoxVGA 512MB/32MB | `[efi] ... login ready`，键盘登录到桌面 | PASS |
| VirtualBox BIOS | floppy/HDD/ISO | 目前失败：floppy `Guru 1155`，HDD/ISO `disk read error`（VBox BIOS 差异，见 docs/vbox.md） | KNOWN |

## 2. 存储 / 输入 / 音频

| 项 | 命令 | 期望 | 状态 |
|---|---|---|---|
| AHCI 真盘 | `-device ahci,id=ahci0 -drive id=d0,file=disk.img,if=none -device ide-hd,drive=d0,bus=ahci0.0` | `ahci: disk0 model=... sectors=...` + `read ok` + `write/read ok` + `/dev/ahci0` | PASS |
| 无盘回退 | 默认 floppy | `ahci: not found, ATA PIO fallback` + `login ready` | PASS |
| 键盘登录 | QMP sendkey `user<TAB>umdos<ENTER>` | `login ok as user` → `login ok, desktop` | PASS |
| 鼠标移动 | QMP `input-send-event` rel | 光标移动，截图 diff > 0 | PASS |
| 鼠标点击 | QMP `btn` 左键 | 打开文件管理器（debugcon 0x31） | PASS |
| AC'97 音频 | `-device AC97,audiodev=snd0 -audiodev wav,id=snd0,path=out.wav` | `[audio] ac97 ready` + `tone played` + 录音非静音 | PASS |
| 无音频回退 | 不带 `-device AC97` | `[audio] no AC'97 codec, silent fallback` + `login ready` | PASS |

## 3. 文件系统 / 应用包

| 项 | 命令 | 期望 | 状态 |
|---|---|---|---|
| UMDFS 读写 | `tools/test_persist.py` | 重启后 PERSIST.TXT 仍在 | PASS |
| 应用包 | 终端 `pkg install HELLO.UMPKG` → `pkg list` → `pkg run hello` | install ok / 1 app / `user: loaded ELF from VFS` / `exit: hello code=0` | PASS |
| 包删除 | `pkg remove hello` | remove ok / `no applications installed` | PASS |
| USB 键鼠（UHCI） | -usb -device usb-kbd -device usb-mouse | [usb] hid keyboard/mouse ready；USB 登录到桌面 | PASS |
| 开始菜单动态项 | — | 尚未接入 UI（CLI 已可用） | TODO |

## 4. 版本一致（五处）

| 位置 | 期望 |
|---|---|
| 镜像名 | `UMDos v2.6.112-dev.17.*` |
| 启动日志 | `[kernel] UMDos v2.6.112-dev.17 (x86_64) kernel starting` |
| 登录界面 | 底部 `UMDos v2.6.112-dev.17` |
| 桌面 About | Start→Programs→About UMDos 弹窗显示版本 |
| /proc/version | `UMDos v2.6.112-dev.17 (x86_64)` / `version: v2.6.112-dev.17` |

## 5. 回归（unicorn）

```
python tools/test_chain.py
python tools/test_p3p4.py
python tools/test_p7p8.py
python tools/test_p9p10.py
python tools/test_p11p12.py
python tools/test_p15p16.py
python tools/test_persist.py
python tools/test_editor.py
python tools/test_edit2.py
python tools/test_p13p14.py
python tools/test_p21.py
python tools/emu_ui.py
python tools/verify_iso.py
```

期望全部 `RESULT: PASS`。

## 6. 可复现构建

```
python build.py            # 连续两次，floppy/hdd/ISO sha256 一致
python tools/build_installer.py
```

## 7. 已知失败 / 未覆盖

1. VirtualBox BIOS 三介质（EFI+ISO 可用）。
2. P20 开始菜单动态应用列表（CLI pkg 已通）。
3. USB 仅 UHCI（USB 1.1）+ 一层 hub；无热插拔/描述符解析。
4. `tools/test_all.py`、`tools/test_mouse.py` 引用已删除的 16 位阶段产物，长期失效。
5. QEMU 高负载下 VBE 早期可能 `no linear framebuffer`；loader 已加 5 次重试，测试脚本另有重试。
