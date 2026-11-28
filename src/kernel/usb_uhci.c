/* usb_uhci.c - UHCI (USB 1.1) 主机控制器 + HID boot 键盘/鼠标（最小实现）
 *
 * 设计要点（对应 UHCI 规范 / QEMU hcd-uhci.c）：
 *   - 帧列表 1024 项、4KB 对齐，每项指向同一个 QH 链：
 *     control QH -> keyboard QH -> mouse QH -> TERMINATE
 *   - TD / QH 都放在内核 .bss（恒等映射，虚拟地址 == 物理地址），16 字节对齐。
 *   - 控制传输：SETUP(DATA0) -> DATA(DATA1 起交替，按 EP0 maxpacket 拆分)
 *     -> STATUS(DATA1)；QH.element 指向第一个 TD，TD.link 串成链。
 *   - 中断 IN：每个端点一个 QH+TD；TD 完成后软件读 8/4 字节报告，
 *     翻转 data toggle，再把 TD 重新挂回 QH.element。
 *   - 完全轮询，不使用 UHCI 中断（USBINTR=0），PS/2 通路保持原样。
 *
 * 参考：Linux uhci-hcd.h 的寄存器/位定义，QEMU hcd-uhci.c 的帧处理语义。
 */
#include "usb_uhci.h"
#include "pci.h"
#include "input.h"
#include "io.h"

/* ---------------- UHCI 寄存器 ---------------- */
#define UHCI_USBCMD     0x00
#define UHCI_USBSTS     0x02
#define UHCI_USBINTR    0x04
#define UHCI_FRNUM      0x06
#define UHCI_FLBASEADD  0x08
#define UHCI_SOFMOD     0x0C
#define UHCI_PORTSC1    0x10

#define UHCI_CMD_RS     0x0001
#define UHCI_CMD_HCRESET 0x0002
#define UHCI_CMD_CF     0x0040

#define UHCI_STS_USBINT 0x0001
#define UHCI_STS_ERR    0x0002
#define UHCI_STS_HSE    0x0008
#define UHCI_STS_HCPE   0x0010
#define UHCI_STS_HCH    0x0020

#define UHCI_PORT_CCS   0x0001
#define UHCI_PORT_CSC   0x0002
#define UHCI_PORT_PED   0x0004
#define UHCI_PORT_PEDC  0x0008
#define UHCI_PORT_LSDA  0x0100
#define UHCI_PORT_PR    0x0200

/* ---------------- TD / QH ---------------- */
#define TD_PID_SETUP    0x2D
#define TD_PID_IN       0x69
#define TD_PID_OUT      0xE1

#define TD_SPD          (1u << 29)
#define TD_CERR3        (3u << 27)
#define TD_LS           (1u << 26)
#define TD_IOC          (1u << 24)
#define TD_ACTIVE       (1u << 23)
#define TD_STALL        (1u << 22)
#define TD_DBUFERR      (1u << 21)
#define TD_BABBLE       (1u << 20)
#define TD_NAK          (1u << 19)
#define TD_CRCTIMEO     (1u << 18)
#define TD_BITSTUFF     (1u << 17)

#define TD_ERR_MASK     (TD_STALL | TD_DBUFERR | TD_BABBLE | TD_CRCTIMEO | TD_BITSTUFF)

typedef struct {
    volatile u32 link;
    volatile u32 element;
    u32 sw[2];
} __attribute__((aligned(16))) uhci_qh_t;

typedef struct {
    volatile u32 link;
    volatile u32 status;
    volatile u32 token;
    volatile u32 buffer;
} __attribute__((aligned(16))) uhci_td_t;

#define QH_LINK(p)      (((u32)(uintptr_t)(p)) | 0x2u)   /* 指向 QH */
#define TD_LINK(p)      ((u32)(uintptr_t)(p))            /* 指向 TD */
#define PTR_TERM        0x1u

/* ---------------- 静态 DMA 内存（恒等映射） ---------------- */
#define CTRL_TDS 40

static u32 uhci_fl[1024] __attribute__((aligned(4096)));
static uhci_qh_t qh_ctrl __attribute__((aligned(16)));
static uhci_qh_t qh_int[2] __attribute__((aligned(16)));
static uhci_td_t td_ctrl[CTRL_TDS] __attribute__((aligned(16)));
static uhci_td_t td_int[2] __attribute__((aligned(16)));
static u8 ctrl_buf[256] __attribute__((aligned(16)));
static u8 int_buf[2][8] __attribute__((aligned(16)));
static u8 setup_buf[8] __attribute__((aligned(16)));

static u16 uhci_io;
static int  uhci_inited;

typedef struct {
    int ready;
    int present;
    u8  addr;
    u8  ep;             /* endpoint number (1..15) */
    u8  proto;          /* 1 = keyboard, 2 = mouse */
    u8  ls;             /* low speed */
    u8  toggle;         /* interrupt IN data toggle */
    u8  iface;
    u16 mps;
    u32 reports;
    u32 errors;
} hid_dev_t;

static hid_dev_t hid_kbd;
static hid_dev_t hid_mouse;
static u8 usb_next_addr = 1;

static int uhci_probe_addr(u8 addr, int ls, int depth);

/* 键盘上一次的报告，用于把“当前按下集合”变成 make/break 边沿 */
static u8 kbd_prev[8];

/* ---------------- 小工具 ---------------- */
static void log_report(const char *prefix, const u8 *b, int n)
{
    char line[128];
    char *p = line;
    p = kputs(p, prefix);
    for (int i = 0; i < n && i < 8; i++) {
        p = kputs(p, " ");
        p = itou(b[i], p, 16, 2);
    }
    p = kputs(p, "\n");
    serial_puts(line);
}

static u32 td_actual(u32 status)
{
    /* Actual Length 编码为 n-1；0x7FF 表示 0 字节 */
    return ((status & 0x7FFu) + 1u) & 0x7FFu;
}

static u32 td_token(u8 pid, u8 addr, u8 ep, int toggle, u16 len)
{
    return (u32)pid | ((u32)addr << 8) | ((u32)ep << 15) |
           (toggle ? (1u << 19) : 0u) |
           ((((u32)len - 1u) & 0x7FFu) << 21);
}

static void td_build(uhci_td_t *td, u8 pid, u8 addr, u8 ep, int toggle,
                     u16 len, const void *buf, int ls, int ioc)
{
    td->link = PTR_TERM;
    td->status = TD_ACTIVE | TD_CERR3 | (ls ? TD_LS : 0u) | (ioc ? TD_IOC : 0u);
    td->token = td_token(pid, addr, ep, toggle, len);
    td->buffer = (u32)(uintptr_t)buf;
}

/* 等待 n 个 USB 帧（FRNUM 每次变化 = 1ms），带自旋上限防止控制器停住时死等 */
static void uhci_frame_delay(u32 n)
{
    u16 last = inw(uhci_io + UHCI_FRNUM);
    u32 got = 0, spin = 0;
    while (got < n && spin < 100000000u) {
        u16 now = inw(uhci_io + UHCI_FRNUM);
        if (now != last) {
            last = now;
            got++;
        }
        spin++;
    }
}

/* 控制器只处理有限个 TD/帧，这里等 QH.element 回到 TERMINATE（控制传输完成） */
static int uhci_wait_ctrl(void)
{
    u16 last = inw(uhci_io + UHCI_FRNUM);
    u32 frames = 0, spin = 0;

    while (qh_ctrl.element != PTR_TERM) {
        if (++spin > 200000000u)
            return -3;
        if ((spin & 0xFFFFu) == 0) {
            u16 now = inw(uhci_io + UHCI_FRNUM);
            if (now != last) {
                last = now;
                if (++frames > 300)
                    return -2;
            }
        }
    }
    return 0;
}

/* ---------------- 控制传输 ---------------- */
static int uhci_control(u8 addr, u8 mps, int ls, u8 bm, u8 br,
                        u16 val, u16 idx, u16 len, u8 *data, int *actual)
{
    if (!mps || len > sizeof(ctrl_buf))
        return -1;

    setup_buf[0] = bm;
    setup_buf[1] = br;
    setup_buf[2] = (u8)(val & 0xFF);
    setup_buf[3] = (u8)(val >> 8);
    setup_buf[4] = (u8)(idx & 0xFF);
    setup_buf[5] = (u8)(idx >> 8);
    setup_buf[6] = (u8)(len & 0xFF);
    setup_buf[7] = (u8)(len >> 8);

    int in = (bm & 0x80) != 0;
    int nt = 0;

    uhci_td_t *first = &td_ctrl[nt++];
    td_build(first, TD_PID_SETUP, addr, 0, 0, 8, setup_buf, ls, 0);
    uhci_td_t *prev = first;

    uhci_td_t *datas[CTRL_TDS];
    int ndata = 0;
    if (len) {
        u16 off = 0;
        int toggle = 1;
        while (off < len) {
            u16 chunk = (u16)(len - off);
            if (chunk > mps)
                chunk = mps;
            if (nt >= CTRL_TDS - 1)
                return -1;
            uhci_td_t *td = &td_ctrl[nt++];
            td_build(td, in ? TD_PID_IN : TD_PID_OUT, addr, 0, toggle,
                     chunk, data + off, ls, 0);
            prev->link = TD_LINK(td);
            prev = td;
            datas[ndata++] = td;
            toggle ^= 1;
            off = (u16)(off + chunk);
        }
    }

    uhci_td_t *status = &td_ctrl[nt++];
    td_build(status, in ? TD_PID_OUT : TD_PID_IN, addr, 0, 1, 0, 0, ls, 0);
    prev->link = TD_LINK(status);
    status->link = PTR_TERM;

    qh_ctrl.element = PTR_TERM;                 /* 先摘链，避免改到在途 TD */
    qh_ctrl.element = TD_LINK(first);

    int rc = uhci_wait_ctrl();
    if (rc) {
        char line[96], *p = line;
        p = kputs(p, "[usb] ctrl timeout req=");
        p = itou(br, p, 16, 2);
        p = kputs(p, " qh=");
        p = itou(qh_ctrl.element, p, 16, 8);
        p = kputs(p, "\n");
        serial_puts(line);
        qh_ctrl.element = PTR_TERM;
        return rc;
    }

    int got = 0;
    for (int i = 0; i < ndata; i++) {
        u32 st = datas[i]->status;
        if (st & TD_ERR_MASK) {
            char line[96], *p = line;
            p = kputs(p, "[usb] ctrl data err td=");
            p = itou(datas[i]->token & 0xFF, p, 16, 2);
            p = kputs(p, " st=");
            p = itou(st, p, 16, 8);
            p = kputs(p, "\n");
            serial_puts(line);
            return -2;
        }
        got += (int)td_actual(st);
    }
    if (status->status & TD_ERR_MASK) {
        char line[96], *p = line;
        p = kputs(p, "[usb] ctrl status err st=");
        p = itou(status->status, p, 16, 8);
        p = kputs(p, "\n");
        serial_puts(line);
        return -3;
    }
    if (actual)
        *actual = got;
    return 0;
}

/* ---------------- HID 报告解析 ---------------- */
static void kbd_report(const u8 *r, int len)
{
    u8 rep[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < len && i < 8; i++)
        rep[i] = r[i];

    u8 mods = rep[0];
    u8 prev_mods = kbd_prev[0];
    for (int bit = 0; bit < 8; bit++) {
        u8 m = (u8)(1u << bit);
        if ((mods & m) != (prev_mods & m))
            usb_kbd_push((u8)(0xE0 + bit), (mods & m) != 0);
    }

    u8 keys[6];
    for (int i = 0; i < 6; i++)
        keys[i] = rep[2 + i];

    for (int i = 0; i < 6; i++) {
        u8 k = keys[i];
        if (!k)
            continue;
        int was = 0;
        for (int j = 0; j < 6; j++)
            if (kbd_prev[2 + j] == k)
                was = 1;
        if (!was)
            usb_kbd_push(k, 1);
    }
    for (int i = 0; i < 6; i++) {
        u8 k = kbd_prev[2 + i];
        if (!k)
            continue;
        int now = 0;
        for (int j = 0; j < 6; j++)
            if (keys[j] == k)
                now = 1;
        if (!now)
            usb_kbd_push(k, 0);
    }

    for (int i = 0; i < 8; i++)
        kbd_prev[i] = rep[i];
}

static void mouse_report(const u8 *r, int len)
{
    if (len < 3)
        return;
    int dx = (i8)r[1];
    int dy = -(i8)r[2];             /* HID 正 Y 向下；PS/2 正 Y 向上 */
    usb_mouse_push((u8)(r[0] & 0x07), dx, dy);
}

/* ---------------- 端口 / 枚举 ---------------- */
static int uhci_port_reset(int idx, int *ls_out)
{
    u16 reg = (u16)(UHCI_PORTSC1 + idx * 2);
    u16 p = inw(uhci_io + reg);
    char line[96], *q;

    if (!(p & UHCI_PORT_CCS))
        return 0;

    q = line;
    q = kputs(q, "[usb] port");
    q = itou((u32)(idx + 1), q, 10, 0);
    q = kputs(q, " ccs=1 lsda=");
    q = itou((p & UHCI_PORT_LSDA) ? 1 : 0, q, 10, 0);
    q = kputs(q, "\n");
    serial_puts(line);

    /* 复位：PR=1 保持 50ms（USB 规范要求 >=10ms，PIIX 建议 50ms） */
    outw(uhci_io + reg, (u16)((p & (UHCI_PORT_CCS | UHCI_PORT_LSDA)) |
                              UHCI_PORT_PR | UHCI_PORT_CSC | UHCI_PORT_PEDC));
    uhci_frame_delay(50);

    p = inw(uhci_io + reg);
    /* QEMU/真机都不会自动把 PED 置 1（Linux 也是软件写 PED） */
    outw(uhci_io + reg, (u16)((p & (UHCI_PORT_CCS | UHCI_PORT_LSDA)) |
                              UHCI_PORT_PED | UHCI_PORT_CSC | UHCI_PORT_PEDC));
    uhci_frame_delay(20);

    p = inw(uhci_io + reg);
    if (!(p & UHCI_PORT_PED)) {
        outw(uhci_io + reg, (u16)((p & (UHCI_PORT_CCS | UHCI_PORT_LSDA)) |
                                  UHCI_PORT_PED | UHCI_PORT_CSC | UHCI_PORT_PEDC));
        uhci_frame_delay(20);
        p = inw(uhci_io + reg);
    }

    q = line;
    q = kputs(q, "[usb] port");
    q = itou((u32)(idx + 1), q, 10, 0);
    q = kputs(q, " reset ped=");
    q = itou((p & UHCI_PORT_PED) ? 1 : 0, q, 10, 0);
    q = kputs(q, " speed=");
    q = kputs(q, (p & UHCI_PORT_LSDA) ? "low" : "full");
    q = kputs(q, "\n");
    serial_puts(line);

    if (!(p & UHCI_PORT_PED))
        return -1;
    *ls_out = (p & UHCI_PORT_LSDA) != 0;
    return 1;
}

static int hid_setup_int(hid_dev_t *h, uhci_qh_t *qh, uhci_td_t *td, u8 *buf)
{
    h->toggle = 0;
    qh->element = PTR_TERM;
    td_build(td, TD_PID_IN, h->addr, h->ep, h->toggle, h->mps, buf, h->ls, 0);
    qh->element = TD_LINK(td);
    h->ready = 1;
    return 0;
}

/* QEMU 在同一个 UHCI 上挂第二个 usb-kbd/usb-mouse 时，会自动加一个
 * usb-hub（0409:55aa）把鼠标放到 hub 端口后面。这里做最小 hub 支持：
 * 配置 hub -> 读 hub descriptor -> 逐端口复位 -> 在地址 0 上枚举下游设备。
 * 只支持一层 hub（QEMU 默认拓扑足够；真机多级 hub 留作后续）。 */
static void hub_scan(u8 hub_addr, u8 hub_mps, int hub_ls, int depth)
{
    char line[128], *p;
    int got = 0;
    int rc;

    if (depth >= 2)
        return;

    rc = uhci_control(hub_addr, hub_mps, hub_ls, 0xA0, 0x06, 0x2900, 0,
                      9, ctrl_buf, &got);
    if (rc || got < 3) {
        serial_puts("[usb] hub descriptor failed\n");
        return;
    }
    int nports = ctrl_buf[2];
    if (nports > 8)
        nports = 8;

    p = line;
    p = kputs(p, "[usb] hub addr=");
    p = itou(hub_addr, p, 10, 0);
    p = kputs(p, " ports=");
    p = itou((u32)nports, p, 10, 0);
    p = kputs(p, "\n");
    serial_puts(line);

    for (int port = 1; port <= nports; port++) {
        u16 st = 0;

        /* 端口上电：QEMU 默认常开（port-power=false，请求被忽略），
         * 真机 hub 需要 SET_FEATURE(PORT_POWER) 后等 >=2ms。 */
        uhci_control(hub_addr, hub_mps, hub_ls, 0x23, 0x03, 8, (u16)port, 0, 0, 0);
        uhci_frame_delay(10);

        rc = uhci_control(hub_addr, hub_mps, hub_ls, 0xA3, 0x00, 0,
                          (u16)port, 4, ctrl_buf, &got);
        if (rc || got < 2)
            continue;
        st = (u16)(ctrl_buf[0] | (ctrl_buf[1] << 8));
        if (!(st & 0x0001))                 /* PORT_CONNECTION */
            continue;

        /* SET_FEATURE(PORT_RESET)；QEMU 立即完成复位并置 ENABLE */
        uhci_control(hub_addr, hub_mps, hub_ls, 0x23, 0x03, 4, (u16)port, 0, 0, 0);
        uhci_frame_delay(50);

        int ok = 0, ls = 0;
        for (int t = 0; t < 30; t++) {
            rc = uhci_control(hub_addr, hub_mps, hub_ls, 0xA3, 0x00, 0,
                              (u16)port, 4, ctrl_buf, &got);
            if (rc == 0 && got >= 2) {
                st = (u16)(ctrl_buf[0] | (ctrl_buf[1] << 8));
                if (st & 0x0002) {          /* PORT_ENABLE */
                    ok = 1;
                    ls = (st & 0x0200) != 0; /* PORT_LOW_SPEED */
                    break;
                }
            }
            uhci_frame_delay(10);
        }
        if (!ok) {
            p = line;
            p = kputs(p, "[usb] hub port");
            p = itou((u32)port, p, 10, 0);
            p = kputs(p, " reset failed\n");
            serial_puts(line);
            continue;
        }

        /* 清 change 位（C_RESET=20 / C_CONNECTION=16），失败不影响枚举 */
        uhci_control(hub_addr, hub_mps, hub_ls, 0x23, 0x01, 20, (u16)port, 0, 0, 0);
        uhci_control(hub_addr, hub_mps, hub_ls, 0x23, 0x01, 16, (u16)port, 0, 0, 0);

        if (usb_next_addr >= 127)
            break;
        u8 child = usb_next_addr++;
        uhci_probe_addr(child, ls, depth + 1);
    }
}

static int uhci_probe_addr(u8 addr, int ls, int depth)
{
    char line[160], *p;
    int rc;
    u8 first8[8];
    int got = 0;

    /* 1) 默认地址 0、EP0 最大包 8：先读设备描述符前 8 字节拿 bMaxPacketSize0 */
    rc = uhci_control(0, 8, ls, 0x80, 0x06, 0x0100, 0, 8, ctrl_buf, &got);
    if (rc || got < 8) {
        p = line;
        p = kputs(p, "[usb] addr");
        p = itou(addr, p, 10, 0);
        p = kputs(p, " device desc(8) failed\n");
        serial_puts(line);
        return -1;
    }
    for (int i = 0; i < 8; i++)
        first8[i] = ctrl_buf[i];

    u8 mps0 = first8[7];
    if (mps0 != 8 && mps0 != 16 && mps0 != 32 && mps0 != 64)
        mps0 = 8;

    /* 2) SET_ADDRESS（在地址 0 上完成） */
    rc = uhci_control(0, 8, ls, 0x00, 0x05, addr, 0, 0, 0, 0);
    if (rc) {
        p = line;
        p = kputs(p, "[usb] set_address failed addr=");
        p = itou(addr, p, 10, 0);
        p = kputs(p, "\n");
        serial_puts(line);
        return -1;
    }
    uhci_frame_delay(2);

    /* 3) 完整设备描述符 */
    rc = uhci_control(addr, mps0, ls, 0x80, 0x06, 0x0100, 0, 18, ctrl_buf, &got);
    if (rc || got < 18) {
        p = line;
        p = kputs(p, "[usb] device desc(18) failed addr=");
        p = itou(addr, p, 10, 0);
        p = kputs(p, "\n");
        serial_puts(line);
        return -1;
    }
    u16 vid = (u16)(ctrl_buf[8] | (ctrl_buf[9] << 8));
    u16 pid = (u16)(ctrl_buf[10] | (ctrl_buf[11] << 8));
    u16 bcdusb = (u16)(ctrl_buf[2] | (ctrl_buf[3] << 8));

    p = line;
    p = kputs(p, "[usb] dev addr=");
    p = itou(addr, p, 10, 0);
    p = kputs(p, " vid=");
    p = itou(vid, p, 16, 4);
    p = kputs(p, " pid=");
    p = itou(pid, p, 16, 4);
    p = kputs(p, " bcdUSB=");
    p = itou(bcdusb, p, 16, 4);
    p = kputs(p, " mps0=");
    p = itou(mps0, p, 10, 0);
    p = kputs(p, "\n");
    serial_puts(line);

    /* 4) 配置描述符：先 9 字节拿 wTotalLength，再读完整 */
    rc = uhci_control(addr, mps0, ls, 0x80, 0x06, 0x0200, 0, 9, ctrl_buf, &got);
    if (rc || got < 9) {
        p = line;
        p = kputs(p, "[usb] config desc(9) failed\n");
        serial_puts(line);
        return -1;
    }
    int total = ctrl_buf[2] | (ctrl_buf[3] << 8);
    if (total < 9 || total > 255)
        total = 9;
    rc = uhci_control(addr, mps0, ls, 0x80, 0x06, 0x0200, 0, (u16)total, ctrl_buf, &got);
    if (rc || got < 9) {
        p = line;
        p = kputs(p, "[usb] config desc(full) failed\n");
        serial_puts(line);
        return -1;
    }

    int ifclass = 0, subclass = 0, proto = 0, iface = 0;
    u8 ep = 0;
    u16 mps = 0;
    int off = 0;
    while (off + 2 <= got) {
        u8 blen = ctrl_buf[off];
        u8 type = ctrl_buf[off + 1];
        if (blen < 2 || off + blen > got)
            break;
        if (type == 4 && blen >= 9) {           /* INTERFACE */
            ifclass = ctrl_buf[off + 5];
            subclass = ctrl_buf[off + 6];
            proto = ctrl_buf[off + 7];
            iface = ctrl_buf[off + 2];
        } else if (type == 5 && blen >= 7 && ifclass == 3 && !ep) { /* ENDPOINT */
            u8 ea = ctrl_buf[off + 2];
            u8 at = ctrl_buf[off + 3];
            u16 mp = (u16)(ctrl_buf[off + 4] | (ctrl_buf[off + 5] << 8));
            if ((ea & 0x80) && ((at & 3) == 3)) {
                ep = ea;
                mps = mp & 0x7FF;
            }
        }
        off += blen;
    }

    p = line;
    p = kputs(p, "[usb] cfg addr=");
    p = itou(addr, p, 10, 0);
    p = kputs(p, " total=");
    p = itou((u32)total, p, 10, 0);
    p = kputs(p, " class=");
    p = itou((u32)ifclass, p, 16, 2);
    p = kputs(p, " sub=");
    p = itou((u32)subclass, p, 16, 2);
    p = kputs(p, " proto=");
    p = itou((u32)proto, p, 10, 0);
    p = kputs(p, " ep=");
    p = itou(ep, p, 16, 2);
    p = kputs(p, " mps=");
    p = itou(mps, p, 10, 0);
    p = kputs(p, "\n");
    serial_puts(line);

    /* QEMU 自动挂的 usb-hub：配置后扫描下游端口 */
    if (ifclass == 9 && subclass == 0) {
        rc = uhci_control(addr, mps0, ls, 0x00, 0x09, 1, 0, 0, 0, 0);
        if (rc) {
            serial_puts("[usb] hub set_configuration failed\n");
            return -1;
        }
        hub_scan(addr, mps0, ls, depth);
        return 0;
    }

    if (ifclass != 3 || subclass != 1 || (proto != 1 && proto != 2) || !ep) {
        p = line;
        p = kputs(p, "[usb] not a boot HID device, skipped\n");
        serial_puts(line);
        return -1;
    }

    hid_dev_t *h = (proto == 1) ? &hid_kbd : &hid_mouse;
    if (h->present) {
        p = line;
        p = kputs(p, "[usb] second HID of same kind ignored\n");
        serial_puts(line);
        return -1;
    }

    /* 5) SET_CONFIGURATION(1) */
    rc = uhci_control(addr, mps0, ls, 0x00, 0x09, 1, 0, 0, 0, 0);
    if (rc) {
        p = line;
        p = kputs(p, "[usb] set_configuration failed\n");
        serial_puts(line);
        return -1;
    }

    /* 6) HID boot 协议：SET_PROTOCOL(0) + SET_IDLE(0) */
    uhci_control(addr, mps0, ls, 0x21, 0x0B, 0, (u16)iface, 0, 0, 0);
    uhci_control(addr, mps0, ls, 0x21, 0x0A, 0, (u16)iface, 0, 0, 0);

    h->addr = addr;
    h->ep = (u8)(ep & 0x0F);
    h->proto = (u8)proto;
    h->ls = (u8)(ls ? 1 : 0);
    h->iface = (u8)iface;
    h->mps = mps ? mps : 8;
    h->present = 1;

    /* 7) GET_REPORT：空闲时也应返回全 0 的 boot 报告（QEMU 支持） */
    int rlen = (h->mps < 8) ? (int)h->mps : 8;
    if (h->proto == 2 && rlen > 4)
        rlen = 4;
    rc = uhci_control(addr, mps0, ls, 0xA1, 0x01, 0x0100, (u16)iface,
                      (u16)rlen, ctrl_buf, &got);
    if (rc == 0 && got > 0) {
        if (h->proto == 1)
            log_report("[usb] hid kbd get_report:", ctrl_buf, got);
        else
            log_report("[usb] hid mouse get_report:", ctrl_buf, got);
    }

    int idx = (h->proto == 1) ? 0 : 1;
    hid_setup_int(h, &qh_int[idx], &td_int[idx], int_buf[idx]);

    p = line;
    p = kputs(p, (h->proto == 1) ? "[usb] hid keyboard ready addr="
                                 : "[usb] hid mouse ready addr=");
    p = itou(addr, p, 10, 0);
    p = kputs(p, " ep=");
    p = itou(ep, p, 16, 2);
    p = kputs(p, " mps=");
    p = itou(h->mps, p, 10, 0);
    p = kputs(p, " protocol=boot\n");
    serial_puts(line);
    return 0;
}

/* ---------------- 初始化 ---------------- */
void usb_uhci_init(void)
{
    pci_dev_t d;
    char line[160], *p;
    u16 cmd, sts;
    int i;

    if (pci_find_uhci(&d) != 0) {
        serial_puts("[usb] uhci not found (class 0c/03/00)\n");
        return;
    }

    uhci_io = (u16)(d.bar4 & ~0x3u);
    u32 pci_cmd0 = pci_read32(d.bus, d.dev, d.func, 0x04);
    pci_write32(d.bus, d.dev, d.func, 0x04, pci_cmd0 | 0x0005u); /* I/O + BM */
    u32 pci_cmd1 = pci_read32(d.bus, d.dev, d.func, 0x04);

    p = line;
    p = kputs(p, "[usb] uhci pci=");
    p = itou(d.vendor, p, 16, 4);
    p = kputs(p, ":");
    p = itou(d.device, p, 16, 4);
    p = kputs(p, " bus=");
    p = itou(d.bus, p, 10, 0);
    p = kputs(p, " dev=");
    p = itou(d.dev, p, 10, 0);
    p = kputs(p, " fn=");
    p = itou(d.func, p, 10, 0);
    p = kputs(p, " bar=");
    p = itou(uhci_io, p, 16, 4);
    p = kputs(p, " ports=2");
    p = kputs(p, "\n");
    serial_puts(line);

    if (!(d.bar4 & 1u) || !uhci_io) {
        serial_puts("[usb] uhci BAR4 is not I/O space\n");
        return;
    }

    p = line;
    p = kputs(p, "[usb] uhci pci_cmd=");
    p = itou(pci_cmd0, p, 16, 4);
    p = kputs(p, "->");
    p = itou(pci_cmd1, p, 16, 4);
    p = kputs(p, "\n");
    serial_puts(line);

    cmd = inw(uhci_io + UHCI_USBCMD);
    sts = inw(uhci_io + UHCI_USBSTS);
    p = line;
    p = kputs(p, "[usb] uhci usbcmd=");
    p = itou(cmd, p, 16, 4);
    p = kputs(p, " usbsts=");
    p = itou(sts, p, 16, 4);
    p = kputs(p, "\n");
    serial_puts(line);

    /* 复位控制器 */
    outw(uhci_io + UHCI_USBCMD, UHCI_CMD_HCRESET);
    for (i = 0; i < 1000000; i++) {
        if (!(inw(uhci_io + UHCI_USBCMD) & UHCI_CMD_HCRESET))
            break;
    }
    outw(uhci_io + UHCI_USBSTS, 0x3F);          /* W1C 清状态 */
    outw(uhci_io + UHCI_USBINTR, 0);            /* 轮询，不用中断 */

    /* 帧列表：1024 项全部指向同一条 QH 链 */
    qh_ctrl.link = QH_LINK(&qh_int[0]);
    qh_ctrl.element = PTR_TERM;
    qh_int[0].link = QH_LINK(&qh_int[1]);
    qh_int[0].element = PTR_TERM;
    qh_int[1].link = PTR_TERM;
    qh_int[1].element = PTR_TERM;
    for (i = 0; i < 1024; i++)
        uhci_fl[i] = QH_LINK(&qh_ctrl);

    outw(uhci_io + UHCI_FRNUM, 0);
    outl(uhci_io + UHCI_FLBASEADD, (u32)(uintptr_t)uhci_fl);
    outb(uhci_io + UHCI_SOFMOD, 64);
    outw(uhci_io + UHCI_USBCMD, UHCI_CMD_RS | UHCI_CMD_CF);

    sts = 0;
    for (i = 0; i < 2000000; i++) {
        sts = inw(uhci_io + UHCI_USBSTS);
        if (!(sts & UHCI_STS_HCH))
            break;
    }

    p = line;
    p = kputs(p, "[usb] uhci reset cmd=");
    p = itou(inw(uhci_io + UHCI_USBCMD), p, 16, 4);
    p = kputs(p, " sts=");
    p = itou(sts, p, 16, 4);
    p = kputs(p, "\n");
    serial_puts(line);

    if (sts & UHCI_STS_HCH) {
        serial_puts("[usb] uhci failed to start (HCHalted)\n");
        return;
    }

    uhci_inited = 1;
    usb_next_addr = 1;
    uhci_frame_delay(5);

    /* 枚举两个根端口（PIIX3 UHCI 固定 2 个） */
    for (int port = 0; port < 2; port++) {
        int ls = 0;
        int r = uhci_port_reset(port, &ls);
        if (r == 1) {
            if (usb_next_addr < 127) {
                u8 addr = usb_next_addr++;
                uhci_probe_addr(addr, ls, 0);
            }
        } else if (r < 0) {
            p = line;
            p = kputs(p, "[usb] port");
            p = itou((u32)(port + 1), p, 10, 0);
            p = kputs(p, " enable failed\n");
            serial_puts(line);
        }
    }

    if (!hid_kbd.ready)
        serial_puts("[usb] hid keyboard not present\n");
    if (!hid_mouse.ready)
        serial_puts("[usb] hid mouse not present\n");
    p = line;
    p = kputs(p, "[usb] uhci init done, devices=");
    p = itou((u32)((hid_kbd.ready ? 1 : 0) + (hid_mouse.ready ? 1 : 0)), p, 10, 0);
    p = kputs(p, "\n");
    serial_puts(line);
}

int usb_uhci_ready(void) { return uhci_inited; }

/* ---------------- 轮询 interrupt IN ---------------- */
static void uhci_poll_hid(hid_dev_t *h, uhci_qh_t *qh, uhci_td_t *td, u8 *buf)
{
    if (!h->ready)
        return;

    u32 st = td->status;
    if (st & TD_ACTIVE)
        return;                         /* 设备还没数据（NAK）或尚未轮询到 */

    u32 actual = td_actual(st);
    if (actual > h->mps)
        actual = h->mps;

    if (st & TD_ERR_MASK) {
        char line[96], *p = line;
        p = kputs(p, "[usb] hid int err addr=");
        p = itou(h->addr, p, 10, 0);
        p = kputs(p, " st=");
        p = itou(st, p, 16, 8);
        p = kputs(p, "\n");
        serial_puts(line);
        h->errors++;
        if (h->errors > 3) {
            h->ready = 0;
            return;
        }
    } else if (actual) {
        /* 键盘报告量小，全部打印（登录证据）；鼠标移动可能很频繁，限频 */
        if (h->proto == 1 || h->reports < 8 || (h->reports % 16) == 0) {
            if (h->proto == 1)
                log_report("[usb] kbd report:", buf, (int)actual);
            else
                log_report("[usb] mouse report:", buf, (int)actual);
        }
        if (h->proto == 1)
            kbd_report(buf, (int)actual);
        else
            mouse_report(buf, (int)actual);
    }
    h->reports++;
    h->toggle ^= 1;

    /* 先摘链再改 TD，最后重新挂回 QH.element */
    qh->element = PTR_TERM;
    td_build(td, TD_PID_IN, h->addr, h->ep, h->toggle, h->mps, buf, h->ls, 0);
    qh->element = TD_LINK(td);
}

void usb_uhci_poll(void)
{
    if (!uhci_inited)
        return;
    uhci_poll_hid(&hid_kbd, &qh_int[0], &td_int[0], int_buf[0]);
    uhci_poll_hid(&hid_mouse, &qh_int[1], &td_int[1], int_buf[1]);
}
