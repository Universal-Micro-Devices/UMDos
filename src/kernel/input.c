/* input.c - PS/2 键盘与鼠标
 *
 * 输入以 8042 轮询为主：input_poll 定时读 0x64/0x60，用状态位 bit5
 * 区分键盘/鼠标字节，再分别进入扫描码翻译和 3 字节鼠标组包。
 * IRQ1/IRQ12 入口保留（本版本 irq.c 已屏蔽这两条线）；如果以后重新打开，
 * 两条路径都以 OBF 为准，并用 cli 保护，同一字节只会被消费一次。
 */
#include "input.h"
#include "spinlock.h"
#include "io.h"
#include "usb_uhci.h"

static int shift_down;
static int caps_lock;
static int ctrl_down;
static int extended;

static const char map_normal[128] = {
    0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 8, 9,
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', 13, 0,
    'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\',
    'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0, '*', 0, ' ', 0,
};

static const char map_shift[128] = {
    0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 8, 9,
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', 13, 0,
    'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0, '|',
    'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0, '*', 0, ' ', 0,
};

/* ---------------- 环形缓冲 ---------------- */
#define RING 64
static volatile u8 kb_ring[RING];
static volatile u32 kb_h, kb_t;
static volatile u8 ms_ring[RING];
static volatile u32 ms_h, ms_t;
static volatile u32 irq_seen;
static u8 ms_pkt[3];
static int ms_n;

static void ps2_wait_write(void)
{
    for (int i = 0; i < 100000; i++)
        if (!(inb(0x64) & 2)) return;
}

/* P18：初始化 PS/2 鼠标（8042 辅助端口 + 数据上报）
 *
 * 采用 8042 轮询而不是 IRQ12，所以这里只做三件事：
 *   A8      打开辅助端口（同时清掉 SeaBIOS 留下的“禁止鼠标”命令字节位）
 *   D4 F4   让鼠标进入流模式、开始上报
 * 不再读/写命令字节：
 *   - 读 0x20 的应答 0x41 会被 8042 当成键盘数据抬 IRQ1，产生一个假的
 *     键盘字节（irq_seen=1），破坏轮询兜底；
 *   - 不使能 IRQ12，鼠标数据只由 input_poll 从 0x60 读走，不会出现
 *     “ACK 0xFA 被 IRQ12 当成包首”的错位。
 * 命令期间关中断，ACK 由本函数自己读走；不进入环形缓冲。
 */
static void mouse_init(void)
{
    u64 fl = irq_save();

    /* 丢掉进入前残留的输出字节（此时中断已关，不会再有新的） */
    for (int i = 0; i < 16 && (inb(0x64) & 1); i++)
        (void)inb(0x60);

    ps2_wait_write(); outb(0x64, 0xA8);          /* 打开辅助端口 */
    ps2_wait_write(); outb(0x64, 0xD4);          /* 下一字节发给鼠标 */
    ps2_wait_write(); outb(0x60, 0xF4);          /* 使能数据上报 */

    /* 等鼠标的 ACK(0xFA)；只从辅助端口读，别的来源丢弃 */
    int ack = -1;
    for (int i = 0; i < 100000; i++) {
        u8 st = inb(0x64);
        if (!(st & 1)) continue;
        u8 d = inb(0x60);
        if (st & 0x20) { ack = d; break; }
    }
    serial_puts("[kernel] mouse: aux on (poll) ack=");
    if (ack < 0)
        serial_puts("--");
    else
        { char b[8]; itou((u8)ack, b, 16, 2); serial_puts(b); }
    serial_puts("\n");

    /* ACK 之后残余的字节不进组包器；环形缓冲从干净状态开始 */
    for (int i = 0; i < 16 && (inb(0x64) & 1); i++)
        (void)inb(0x60);
    ms_h = ms_t = 0;
    ms_n = 0;
    irq_seen = 0;
    irq_restore(fl);
}

static void kb_push(u8 b)
{
    u32 n = (kb_h + 1) % RING;
    if (n != kb_t) {
        kb_ring[kb_h] = b;
        kb_h = n;
    }
}

static void ms_push(u8 b)
{
    u32 n = (ms_h + 1) % RING;
    if (n != ms_t) {
        ms_ring[ms_h] = b;
        ms_h = n;
    }
}

static int kb_pop(u8 *b)
{
    if (kb_h == kb_t) return 0;
    *b = kb_ring[kb_t];
    kb_t = (kb_t + 1) % RING;
    return 1;
}

static int ms_pop(u8 *b)
{
    if (ms_h == ms_t) return 0;
    *b = ms_ring[ms_t];
    ms_t = (ms_t + 1) % RING;
    return 1;
}

/* ---------------- USB HID boot 报告入口 ----------------
 *
 * USB 键盘报告里的 usage 先翻成 PS/2 set-1 扫描码，再走上面的 translate()，
 * 这样 Shift/Caps/Ctrl 和扩展键逻辑与 PS/2 完全复用。
 * USB 鼠标报告则拼成 PS/2 的 3 字节包，交给 mouse_try() 组包。
 */
static int hid_scancode(u8 usage, int *ext)
{
    static const u8 letters[26] = {
        0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24,
        0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14,
        0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C,
    };

    *ext = 0;
    if (usage >= 0x04 && usage <= 0x1D)
        return letters[usage - 0x04];
    if (usage >= 0x1E && usage <= 0x26)          /* 1..9,0 */
        return 0x02 + (usage - 0x1E);
    if (usage >= 0x39 && usage <= 0x42)          /* F1..F10 */
        return 0x3B + (usage - 0x39);
    if (usage == 0x43) return 0x57;              /* F11 */
    if (usage == 0x44) return 0x58;              /* F12 */

    switch (usage) {
    case 0x28: return 0x1C;      /* Enter */
    case 0x29: return 0x01;      /* Esc */
    case 0x2A: return 0x0E;      /* Backspace */
    case 0x2B: return 0x0F;      /* Tab */
    case 0x2C: return 0x39;      /* Space */
    case 0x2D: return 0x0C;      /* - */
    case 0x2E: return 0x0D;      /* = */
    case 0x2F: return 0x1A;      /* [ */
    case 0x30: return 0x1B;      /* ] */
    case 0x31: return 0x2B;      /* \ */
    case 0x32: return 0x27;      /* ; */
    case 0x33: return 0x28;      /* ' */
    case 0x34: return 0x29;      /* ` */
    case 0x35: return 0x33;      /* , */
    case 0x36: return 0x34;      /* . */
    case 0x37: return 0x35;      /* / */
    case 0x38: return 0x3A;      /* Caps Lock */
    /* 扩展键：translate() 需要先看到 0xE0 */
    case 0x49: *ext = 1; return 0x52;   /* Insert */
    case 0x4A: *ext = 1; return 0x47;   /* Home */
    case 0x4B: *ext = 1; return 0x49;   /* PageUp */
    case 0x4C: *ext = 1; return 0x53;   /* Delete */
    case 0x4D: *ext = 1; return 0x4F;   /* End */
    case 0x4E: *ext = 1; return 0x51;   /* PageDown */
    case 0x4F: *ext = 1; return 0x4D;   /* Right */
    case 0x50: *ext = 1; return 0x4B;   /* Left */
    case 0x51: *ext = 1; return 0x50;   /* Down */
    case 0x52: *ext = 1; return 0x48;   /* Up */
    default: return 0;
    }
}

void usb_kbd_push(u8 usage, int pressed)
{
    /* HID modifier -> PS/2 make/break；translate() 只跟踪 Shift/Ctrl，
     * Alt/GUI 也发出去，保持与物理 PS/2 键盘的行为一致。 */
    if (usage >= 0xE0 && usage <= 0xE7) {
        u8 make, brk;
        switch (usage) {
        case 0xE0: case 0xE4: make = 0x1D; brk = 0x9D; break;  /* Ctrl */
        case 0xE1:            make = 0x2A; brk = 0xAA; break;  /* LShift */
        case 0xE5:            make = 0x36; brk = 0xB6; break;  /* RShift */
        case 0xE2: case 0xE6: make = 0x38; brk = 0xB8; break;  /* Alt */
        default: return;                                      /* GUI 不跟踪 */
        }
        kb_push(pressed ? make : brk);
        return;
    }

    int ext = 0;
    int sc = hid_scancode(usage, &ext);
    if (!sc)
        return;
    if (ext)
        kb_push(0xE0);
    kb_push((u8)(pressed ? sc : (sc | 0x80)));
}

void usb_mouse_push(u8 buttons, int dx, int dy)
{
    if (dx > 127) dx = 127;
    if (dx < -127) dx = -127;
    if (dy > 127) dy = 127;
    if (dy < -127) dy = -127;

    u8 b0 = (u8)(0x08 | (buttons & 0x07));
    if (dx < 0) b0 |= 0x10;
    if (dy < 0) b0 |= 0x20;
    ms_push(b0);
    ms_push((u8)(dx & 0xFF));
    ms_push((u8)(dy & 0xFF));
}

/* IRQ 路径入口（irq.c 已确认 OBF/来源后才调用） */
void kbd_irq_push(u8 scancode) { kb_push(scancode); irq_seen = 1; }
void mouse_irq_push(u8 byte) { ms_push(byte); irq_seen = 1; }
int  input_irq_seen(void) { return (int)irq_seen; }

void input_selftest_expected(void)
{
    kb_t = kb_h;
    ms_t = ms_h;
}

/* 自检结束后恢复“还没有真实 IRQ 到来”的状态，轮询回退才能继续工作 */
void input_selftest_reset(void)
{
    kb_h = kb_t = 0;
    ms_h = ms_t = 0;
    irq_seen = 0;
    ms_n = 0;
}

/* ---------------- 扫描码翻译 ---------------- */
static int translate(u8 data, input_event *ev)
{
    if (data == 0xE0) {
        extended = 1;
        return 0;
    }
    int released = data & 0x80;
    u8 code = data & 0x7F;

    if (extended) {
        extended = 0;
        if (released)
            return 0;
        int k = 0;
        switch (code) {
        case 0x48: k = KEY_UP; break;
        case 0x50: k = KEY_DOWN; break;
        case 0x4B: k = KEY_LEFT; break;
        case 0x4D: k = KEY_RIGHT; break;
        case 0x47: k = KEY_HOME; break;
        case 0x4F: k = KEY_END; break;
        case 0x49: k = KEY_PGUP; break;
        case 0x51: k = KEY_PGDN; break;
        case 0x53: k = KEY_DEL; break;
        default: return 0;
        }
        ev->type = EV_KEY;
        ev->key = k;
        ev->dx = ev->dy = 0;
        ev->buttons = 0;
        ev->shift = shift_down;
        ev->ctrl = ctrl_down;
        return 1;
    }
    if (code == 0x2A || code == 0x36) { shift_down = !released; return 0; }
    if (code == 0x1D) { ctrl_down = !released; return 0; }
    if (code == 0x3A && !released) { caps_lock = !caps_lock; return 0; }
    if (released || code >= 128)
        return 0;

    if (code >= 0x3B && code <= 0x44) {
        ev->type = EV_KEY;
        ev->key = KEY_F2 + (code - 0x3C);
        ev->dx = ev->dy = 0;
        ev->buttons = 0;
        ev->shift = shift_down;
        ev->ctrl = ctrl_down;
        return 1;
    }

    char ch = shift_down ? map_shift[code] : map_normal[code];
    if (ch >= 'a' && ch <= 'z') {
        if (shift_down ^ caps_lock)
            ch = (char)(ch - 'a' + 'A');
    }
    if (!ch)
        return 0;
    ev->type = EV_KEY;
    ev->key = (int)(u8)ch;
    ev->dx = ev->dy = 0;
    ev->buttons = 0;
    ev->shift = shift_down;
    ev->ctrl = ctrl_down;
    return 1;
}

/* ---------------- 初始化 ---------------- */
void input_init(void)
{
    shift_down = caps_lock = ctrl_down = extended = 0;
    kb_h = kb_t = 0;
    ms_h = ms_t = 0;
    /* 清空 8042 输出缓冲里可能残留的字节 */
    for (int i = 0; i < 32; i++) {
        if (!(inb(0x64) & 1)) break;
        (void)inb(0x60);
    }
    mouse_init();
    /* 初始化期间不应产生“真实 IRQ 已生效”的状态；轮询通路始终保留 */
    irq_seen = 0;
    ms_n = 0;
}

int input_shift_down(void) { return shift_down; }

/* ---------------- 鼠标组包 ---------------- */
static int mouse_try(input_event *ev)
{
    while (ms_n < 3) {
        u8 b;
        if (!ms_pop(&b)) break;
        /* 首个字节：bit3 必须为 1，bit6/7 必须为 0。
         * 这样 0xFA(ACK)/0xAA(自检通过)/0xFE 等设备应答不会被误当作包首，
         * 避免 ACK 混入后整条鼠标流错位。 */
        if (ms_n == 0 && ((b & 0xC8) != 0x08)) continue;
        ms_pkt[ms_n++] = b;
    }
    if (ms_n != 3) return 0;
    ms_n = 0;
    int dx = ms_pkt[1] - ((ms_pkt[0] & 0x10) ? 256 : 0);
    int dy = ms_pkt[2] - ((ms_pkt[0] & 0x20) ? 256 : 0);
    ev->type = EV_MOUSE;
    ev->dx = dx;
    ev->dy = dy;
    ev->buttons = ms_pkt[0] & 0x07;
    ev->key = 0;
    ev->shift = shift_down;
    ev->ctrl = ctrl_down;
    return 1;
}

/* ---------------- 事件轮询 ---------------- */
int input_poll(input_event *ev)
{
    /* 0) 8042 轮询兜底（限频）。
     *
     * 本内核在 ring3 返回后不会恢复 IF（user_leave_to_kernel 直接 ret），
     * 因此真 QEMU 上 IRQ1/IRQ12 可能永远不来；这里始终保留一条不依赖
     * 中断的读通路。IRQ 路径和轮询都以 OBF 为准，同一字节只会被消费一次。
     */
    static u32 poll_div;
    if (((++poll_div) & 0x3F) == 0) {
        u64 f = irq_save();
        u8 status = inb(0x64);
        if (status & 1) {
            u8 data = inb(0x60);
            if (status & 0x20) ms_push(data);
            else kb_push(data);
        }
        irq_restore(f);
    }

    /* 0.5) USB HID：限频轮询 UHCI 的 interrupt IN TD（无 UHCI 时立即返回） */
    static u32 usb_div;
    if (((++usb_div) & 0x3F) == 0)
        usb_uhci_poll();

    /* 1) 键盘环形缓冲 */
    for (;;) {
        u8 sc;
        if (!kb_pop(&sc)) break;
        if (translate(sc, ev)) return 1;
    }

    /* 2) 鼠标环形缓冲：凑满 3 字节组成一个包 */
    if (mouse_try(ev)) return 1;

    return 0;
}
