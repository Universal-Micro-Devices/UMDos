# UHCI（USB 1.1）+ HID boot 键盘/鼠标

本版本在 UMDos 核心里加入一个最小 UHCI 主机控制器驱动，目标是 QEMU/真机的
USB 键盘、鼠标，不依赖 UEFI/BIOS 的 USB legacy 支持。

## 1. 实现范围

| 文件 | 内容 |
|---|---|
| `src/kernel/usb_uhci.c` / `.h` | PCI 扫描、控制器复位、帧列表、根端口、控制传输、中断 IN、hub |
| `src/kernel/pci.c` / `.h` | `pci_dev_t.bar4`、`pci_find_uhci()`、使能 I/O + bus master |
| `src/kernel/input.c` / `.h` | `usb_kbd_push()` / `usb_mouse_push()`；`input_poll()` 里轮询 UHCI |
| `src/kernel/kmain.c` | `input_init()` 后调用 `usb_uhci_init()` |
| `build.py` | `KERNEL_C` 加入 `usb_uhci.c` |
| `src/loader.asm` | VBE 调用前显式 `DS=ES=0`（见第 5 节） |
| `tools/usb_uhci_qemu.py` | 真 QEMU 端到端验证脚本 |

初始化流程（`usb_uhci_init`）：

1. `pci_find_class(0x0C, 0x03, 0x00)`，读 BAR4；要求 I/O 空间（bit0=1）。
2. 写 PCI command：I/O space + bus master。
3. `USBCMD.HCRESET`，清 `USBSTS`，`USBINTR=0`（纯轮询）。
4. 建 4KB 对齐的 1024 项帧列表；每项指向 `control QH -> kbd QH -> mouse QH`。
5. `FRNUM=0`、`FLBASEADD=帧列表物理地址`、`SOFMOD=64`、`USBCMD=RS|CF`，
   等 `USBSTS.HCHalted` 清零。
6. 两个根端口：读 `PORTSC.CCS`，`PR` 保持 50ms，软件写 `PED=1`，
   读回速度（LSDA）。
7. 每个端口：`GET_DESCRIPTOR(DEVICE,8)` -> `SET_ADDRESS` ->
   `GET_DESCRIPTOR(DEVICE,18)` -> `GET_DESCRIPTOR(CONFIG)` ->
   `SET_CONFIGURATION(1)` -> HID `SET_PROTOCOL(0)`、`SET_IDLE(0)` ->
   一次 `GET_REPORT`（空闲 boot 报告，全 0）。
8. 给 HID 中断端点建 QH+TD，`input_poll()` 周期读取完成报告。

## 2. QH / TD 关键点

- QH 硬件字段只有 `link`（水平链表）和 `element`（当前 TD）两个 dword，
  16 字节对齐；`link = next_qh | 0x2`，终止为 `1`。
- TD：`link/status/token/buffer` 各 32 位，16 字节对齐。
  - `link`：下一个 TD 地址（不带标志），终止 `1`。
  - `status`：`ACTIVE`(bit23)、`C_ERR=3`(bit27-28)、`LS`(bit26)、`IOC`(bit24)；
    低 11 位是 **actual length - 1**。
  - `token`：PID(bit0-7)、设备地址(bit8-14)、端点(bit15-18)、
    data toggle(bit19)、**expected length - 1(bit21-31)**。
    零长度包的 expected length 编码为 `0x7FF << 21`。
- 控制传输：SETUP(DATA0) -> DATA(DATA1 起交替，按 EP0 `bMaxPacketSize0`
  拆成多个 TD) -> STATUS(DATA1，方向相反)。QH.element 指向第一个 TD。
- QEMU 的 UHCI 每帧只推进链上的一个 TD（TD link 的 depth-first 位为 0 时
  下一帧再从 QH.element 继续），所以 3~5 个 TD 的控制传输要等 3~5ms。
- 中断 IN：QH.element 指向一个 TD；设备 NAK 时 TD 保持 ACTIVE；
  完成后 TD ACTIVE 清零、QH.element 变成 `1`。软件读报告、翻转 toggle、
  先 `QH.element=1` 摘链，重写 TD，再挂回 `QH.element`。

## 3. QEMU 验证命令

QEMU 10.2.50 的 `pc` 机器 **默认 `usb=off`**，不加 `-usb` 时
`-device usb-kbd` 会报 `No 'usb-bus' bus found for device 'usb-kbd'`。
`-usb` 打开的是 PIIX3 自带的 UHCI（`8086:7020`，class `0C/03/00`），
不是 `qemu-xhci`：

```bat
qemu-system-x86_64 -m 512M ^
  -drive format=raw,file="UMDos v2.6.112-dev.17 floppy.img",if=floppy -boot a ^
  -usb -device usb-kbd -device usb-mouse ^
  -display none -serial file:S -monitor none -no-reboot
```

自动验证：

```bat
python tools\usb_uhci_qemu.py
```

脚本会等 `[usb] hid keyboard ready` / `[usb] hid mouse ready`，然后用
QMP `sendkey` 走 USB 键盘、`input-send-event` rel/btn 走 USB 鼠标，
截图并断言串口报告、像素 diff、`[kernel] login ok, desktop`。

QEMU 默认会把第二个 HID 设备挂到一个自动创建的 `usb-hub`（0409:55AA）后面；
驱动支持一层 hub，因此串口会看到：

```
[usb] hub addr=2 ports=8
[usb] dev addr=3 vid=0627 pid=0001 ...
[usb] hid mouse ready addr=3 ...
```

## 4. 已验证结果

- `[usb] uhci pci=8086:7020 bus=0 dev=1 fn=2 bar=C040 ports=2`
- 键盘 `0627:0001`，`ep=81 mps=8`，boot protocol 1。
- 鼠标 `0627:0001`，`ep=81 mps=4`，boot protocol 2（经 QEMU 自动 hub）。
- 键盘报告：`00 00 18 ...`（u）、`00 00 28 ...`（Enter）等。
- 鼠标移动报告：`00 78 2D 00`（+120,+45）；点击 `01 ...` / `00 ...`。
- USB 键盘打 `user`，USB 鼠标点击密码框，USB 键盘打 `umdos`+Enter，
  串口 `[kernel] login ok as user (user)` / `[kernel] login ok, desktop`。
- 截图：`shots/usb-login-before.png`、`usb-login-after-mouse.png`、
  `usb-login-after-click.png`、`usb-desktop.png`；串口：`shots/usb-serial.log`。

## 5. 常见坑（本实现踩过/规避的）

1. **TD token 的 expected length**：bit21-31 是 `len-1`，不是长度本身；
   漏掉它控制器会按 1 字节传输。
2. **QH 的 element 与 TD link**：QH.element 是第一个 TD 地址（不带 bit1）；
   QH 水平链才是 `qh|0x2`。TD 链最后一个 `link=1`。
3. **帧列表物理地址**：必须 4KB 对齐且是物理地址。本内核 0–4GB 恒等映射，
   `.bss` 里的静态数组地址就是物理地址；`pmm_alloc` 也返回恒等地址。
4. **PED 不会自动置位**：QEMU（以及 Linux 的做法）要求软件在端口复位后
   写 `PORTSC.PED=1`；只等 PED 会超时。
5. **USBCMD.RS/CF**：`RS|CF = 0x41`；启动后 `USBSTS.HCHalted` 必须清零，
   否则帧列表不会走。QEMU 的 BIOS 可能已经置了 RS，重新 HCRESET 更稳。
6. **控制传输不能一个 TD 塞完**：数据阶段必须按 EP0 `bMaxPacketSize0`
   拆 TD；QEMU 的 USB 协议栈按 TD 的 expected length 处理。
7. **`-device usb-kbd` 在 QEMU 10.2 下需要 `-usb`**：否则没有 usb-bus。
8. **QMP `sendkey` 的归属**：QEMU 的 USB HID 键盘在 realize 时会
   `qemu_input_handler_activate()` 到 handler 链头，所以本环境里 `sendkey`
   实际投给 USB 键盘；串口 `[usb] kbd report` 是直接证据。若换 QEMU 版本
   导致 PS/2 抢到事件，可改用 `-device usb-kbd,port=1` 或直接以鼠标
   `input-send-event` + `info mice` 验证。
9. **VBE 被 USB legacy 破坏**：加入 `usb-kbd`/`usb-mouse` 后，SeaBIOS 的
   USB legacy 定时器中断会在 loader 调 VBE 时留下非零 `ES`，导致
   `int 10h 4F00` 把信息块写到错误段，`VideoModePtr` 变成 0 或垃圾，
   loader 报 `VBE: no linear framebuffer`。`src/loader.asm` 在 `vbe_init`
   里显式 `DS=ES=0`（并 `cli` 保护）后修复；这不是 USB 驱动本身的 bug，
   但不修就无法在带 USB 设备的 QEMU 里启动。

## 6. 未完成/下一步

- 只支持一层 hub；多级 hub、复合设备、HID report descriptor 解析未做。
- 没有热插拔（端口 CSC 变化后重新枚举）；没有多个 UHCI 控制器。
- 没有用到 UHCI 中断（`USBINTR=0`），全靠 `input_poll()` 轮询；
  高负载下键盘重复率受轮询频率影响。
- 未在真实 UHCI 硬件上验证；QEMU 的 UHCI 不检查 data toggle，
  真机依赖本实现里已翻转的 toggle。
- 低速设备路径已带 `TD_CTRL_LS`，但 QEMU 的 usb-kbd/usb-mouse 都是全速，
  没有实机低速键鼠可测。
