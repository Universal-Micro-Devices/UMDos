/* efi_loader.c - UMDos UEFI 加载器（P13，OVMF 实机路径）
 *
 * 职责：在 UEFI 固件下把内嵌的内核镜像与 UMDFS 镜像装到与 Legacy 链相同的
 *       物理地址，按 head.asm 的约定建恒等映射页表与 bootinfo，随后
 *       ExitBootServices 并跳转内核入口 0x10000（RDI = bootinfo）。
 *
 * 地址约定（与 src/loader.asm / src/head.asm 完全一致）：
 *   0x1000..0x6FFF  页表（PML4/PDPT/4xPD，2MB 大页恒等映射 0..4GB）
 *   0x7000          bootinfo
 *   0x10000         内核镜像（448 扇区窗口，build.py 已补齐）
 *   0x7F000         内核栈（start.asm 设置）
 *   0x80000         UMDFS 镜像（128KB）
 *
 * 串口：所有进度都直接写 COM1（0x3F8, 115200 8N1），不依赖固件 ConOut；
 *       UEFI 控制台（图形帧缓冲）只打印少量关键行，便于人工观察。
 *
 * 说明：UEFI BootServices/SimpleTextOut 结构按 UEFI 2.10 规范布局手工展开，
 *       并对关键偏移做编译期断言，避免“调用错表项”这类静默失败。
 */
#include <stdint.h>
#include <stddef.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define EFIAPI __attribute__((ms_abi))
typedef u64 efi_status;

#define EFI_SUCCESS            0ull
#define EFI_INVALID_PARAMETER  2ull
#define EFI_BUFFER_TOO_SMALL   5ull

/* ---------------- UEFI 基础结构 ---------------- */

typedef struct {
    u64 signature;
    u32 revision;
    u32 header_size;
    u32 crc32;
    u32 reserved;
} efi_table_header;

_Static_assert(sizeof(efi_table_header) == 24, "EFI_TABLE_HEADER must be 24 bytes");

typedef struct { u8 b[16]; } efi_guid;

typedef struct efi_simple_text_output efi_simple_text_output;
struct efi_simple_text_output {
    efi_status (EFIAPI *reset)(efi_simple_text_output *self, u8 extended_verification);
    efi_status (EFIAPI *output_string)(efi_simple_text_output *self, const u16 *string);
    efi_status (EFIAPI *test_string)(efi_simple_text_output *self, const u16 *string);
    /* 其余成员本加载器不用；只取前两项即可 */
};

typedef struct efi_boot_services efi_boot_services;
struct efi_boot_services {
    efi_table_header hdr;
    void *raise_tpl;                                                    /* #0 */
    void *restore_tpl;                                                  /* #1 */
    efi_status (EFIAPI *allocate_pages)(u32 type, u32 memory_type,
                                        u64 pages, u64 *memory);        /* #2 */
    efi_status (EFIAPI *free_pages)(u64 memory, u64 pages);             /* #3 */
    efi_status (EFIAPI *get_memory_map)(u64 *map_size, void *map,
                                        u64 *map_key, u64 *descriptor_size,
                                        u32 *descriptor_version);       /* #4 */
    efi_status (EFIAPI *allocate_pool)(u32 pool_type, u64 size,
                                      void **buffer);                   /* #5 */
    efi_status (EFIAPI *free_pool)(void *buffer);                       /* #6 */
    void *create_event;                                                 /* #7 */
    void *set_timer;                                                    /* #8 */
    void *wait_for_event;                                               /* #9 */
    void *signal_event;                                                 /* #10 */
    void *close_event;                                                  /* #11 */
    void *check_event;                                                  /* #12 */
    void *install_protocol_interface;                                   /* #13 */
    void *reinstall_protocol_interface;                                 /* #14 */
    void *uninstall_protocol_interface;                                 /* #15 */
    void *handle_protocol;                                              /* #16 */
    void *reserved;                                                     /* #17 */
    void *register_protocol_notify;                                     /* #18 */
    void *locate_handle;                                                /* #19 */
    void *locate_device_path;                                           /* #20 */
    void *install_configuration_table;                                  /* #21 */
    void *load_image;                                                   /* #22 */
    void *start_image;                                                  /* #23 */
    void *exit;                                                         /* #24 */
    void *unload_image;                                                 /* #25 */
    efi_status (EFIAPI *exit_boot_services)(void *image_handle,
                                            u64 map_key);               /* #26 */
    void *get_next_monotonic_count;                                     /* #27 */
    void *stall;                                                        /* #28 */
    efi_status (EFIAPI *set_watchdog_timer)(u64 timeout, u64 code,
                                            u64 data_size, u16 *data);  /* #29 */
    void *connect_controller;                                           /* #30 */
    void *disconnect_controller;                                        /* #31 */
    void *open_protocol;                                                /* #32 */
    void *close_protocol;                                               /* #33 */
    void *open_protocol_information;                                    /* #34 */
    void *protocols_per_handle;                                         /* #35 */
    void *locate_handle_buffer;                                         /* #36 */
    efi_status (EFIAPI *locate_protocol)(efi_guid *protocol, void *registration,
                                        void **interface);              /* #37 */
    void *install_multiple_protocol_interfaces;                         /* #38 */
    void *uninstall_multiple_protocol_interfaces;                       /* #39 */
    void *calculate_crc32;                                              /* #40 */
    void *copy_mem;                                                     /* #41 */
    void *set_mem;                                                      /* #42 */
    void *create_event_ex;                                              /* #43 */
};

_Static_assert(offsetof(efi_boot_services, allocate_pages) == 40, "BS.AllocatePages offset");
_Static_assert(offsetof(efi_boot_services, get_memory_map) == 56, "BS.GetMemoryMap offset");
_Static_assert(offsetof(efi_boot_services, exit_boot_services) == 232, "BS.ExitBootServices offset");
_Static_assert(offsetof(efi_boot_services, set_watchdog_timer) == 256, "BS.SetWatchdogTimer offset");
_Static_assert(offsetof(efi_boot_services, locate_protocol) == 320, "BS.LocateProtocol offset");

typedef struct efi_system_table efi_system_table;
struct efi_system_table {
    efi_table_header hdr;
    u16 *firmware_vendor;
    u32 firmware_revision;
    void *console_in_handle;
    void *con_in;
    void *console_out_handle;
    efi_simple_text_output *con_out;
    void *standard_error_handle;
    efi_simple_text_output *std_err;
    void *runtime_services;
    efi_boot_services *boot;
    u64 number_of_table_entries;
    void *configuration_table;
};

_Static_assert(offsetof(efi_system_table, con_out) == 64, "ST.ConOut offset");
_Static_assert(offsetof(efi_system_table, boot) == 96, "ST.BootServices offset");
_Static_assert(offsetof(efi_system_table, number_of_table_entries) == 104,
               "ST.NumberOfTableEntries offset");
_Static_assert(offsetof(efi_system_table, configuration_table) == 112,
               "ST.ConfigurationTable offset");

/* ---------------- EFI 配置表 / ACPI RSDP ---------------- */

typedef struct {
    efi_guid vendor_guid;
    void *vendor_table;
} efi_configuration_table;

_Static_assert(sizeof(efi_configuration_table) == 24, "configuration table entry must be 24 bytes");

/* ACPI 2.0 (and later) RSDP：8868e871-e4f1-11d3-bc22-0080c73c8881 */
static efi_guid acpi20_guid = { { 0x71, 0xE8, 0x68, 0x88, 0xF1, 0xE4, 0xD3, 0x11,
                                 0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81 } };
/* ACPI 1.0 RSDP：eb9d2d30-2d88-11d3-9a16-0090273fc14d */
static efi_guid acpi10_guid = { { 0x30, 0x2D, 0x9D, 0xEB, 0x88, 0x2D, 0xD3, 0x11,
                                 0x9A, 0x16, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D } };

static int guid_eq(const efi_guid *a, const efi_guid *b)
{
    for (int i = 0; i < 16; i++)
        if (a->b[i] != b->b[i]) return 0;
    return 1;
}

/* 从 EFI 配置表取 RSDP 物理地址：先找 ACPI 2.0 GUID，再退到 ACPI 1.0。
 * 配置表在 ExitBootServices 后只读且仍有效，内核可直接按物理地址解析。 */
static u64 find_rsdp(efi_system_table *st, const char **kind)
{
    u64 n = st->number_of_table_entries;
    efi_configuration_table *ct = (efi_configuration_table *)st->configuration_table;
    if (!ct || n == 0) return 0;
    for (int pass = 0; pass < 2; pass++) {
        const efi_guid *want = pass == 0 ? &acpi20_guid : &acpi10_guid;
        for (u64 i = 0; i < n; i++) {
            if (!ct[i].vendor_table) continue;
            if (guid_eq(&ct[i].vendor_guid, want)) {
                if (kind) *kind = pass == 0 ? "ACPI 2.0" : "ACPI 1.0";
                return (u64)ct[i].vendor_table;
            }
        }
    }
    return 0;
}

static int rsdp_sig_ok(u64 addr)
{
    static const char sig[8] = { 'R', 'S', 'D', ' ', 'P', 'T', 'R', ' ' };
    const u8 *p = (const u8 *)addr;
    for (int i = 0; i < 8; i++)
        if (p[i] != (u8)sig[i]) return 0;
    return 1;
}


/* ---------------- GOP ---------------- */

typedef struct {
    u32 version;
    u32 horizontal_resolution;
    u32 vertical_resolution;
    u32 pixel_format;           /* 0 = RGBx, 1 = BGRx */
    u32 red_mask;
    u32 green_mask;
    u32 blue_mask;
    u32 reserved_mask;
    u32 pixels_per_scan_line;
} efi_gop_mode_info;

typedef struct {
    u32 max_mode;
    u32 mode;
    efi_gop_mode_info *info;
    u64 size_of_info;
    u64 frame_buffer_base;
    u64 frame_buffer_size;
} efi_gop_mode;

typedef struct efi_gop efi_gop;
struct efi_gop {
    efi_status (EFIAPI *query_mode)(efi_gop *self, u32 mode_number,
                                    u64 *size_of_info, efi_gop_mode_info **info);
    efi_status (EFIAPI *set_mode)(efi_gop *self, u32 mode_number);
    void *blt;
    efi_gop_mode *mode;
};

static efi_guid gop_guid = { { 0xde, 0xa9, 0x42, 0x90, 0xdc, 0x23, 0x38, 0x4a,
                               0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } };

/* ---------------- 地址约定 ---------------- */

#define PAGE_TABLES     0x1000ull
#define BOOTINFO_ADDR   0x7000ull
#define KERNEL_ADDR     0x10000ull
#define FS_ADDR         0x80000ull
#define KERNEL_MAX      (448ull * 512ull)   /* build.py KERNEL_SECTORS */
#define FS_MAX          (128ull * 1024ull)
#define LOWMEM_START    0x1000ull
#define LOWMEM_END_ALLOC 0x80000ull     /* 只申请到 FS 之前；FS 区在 ExitBootServices 后写 */

#define BOOTINFO_MAGIC  0x31444D55u     /* "UMD1" */
#define MEMMAP_ADDR     0x7100ull       /* EFI 内存图转换出的 E820 表（bootinfo 之后） */
#define MAX_E820        32

/* EFI 内存描述符（UEFI 2.10）：Type/Pad/PhysicalStart/VirtualStart/Pages/Attribute */
#define EFI_CONVENTIONAL_MEMORY 7u

/* 由 gen_embed.py 生成：EFI_KERNEL[] / EFI_KERNEL_LEN / EFI_FS[] / EFI_FS_LEN */
#include "efi_embed.h"

_Static_assert(sizeof(EFI_KERNEL) == KERNEL_MAX, "embedded kernel must be KERNEL_SECTORS*512");
_Static_assert(sizeof(EFI_FS) == FS_MAX, "embedded fs must be 128KB");

/* ---------------- 串口（直接写 COM1） ---------------- */

static inline void outb(u16 port, u8 val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline u8 inb(u16 port)
{
    u8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void serial_init(void)
{
    outb(0x3F8 + 1, 0x00);      /* 关中断 */
    outb(0x3F8 + 3, 0x80);      /* DLAB = 1 */
    outb(0x3F8 + 0, 0x01);      /* divisor = 1 -> 115200 */
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x03);      /* 8N1 */
    outb(0x3F8 + 2, 0xC7);      /* FIFO 打开、清空 */
    outb(0x3F8 + 4, 0x0B);      /* DTR | RTS | OUT2 */
}

static void serial_putc(char c)
{
    for (u32 spin = 0; spin < 1000000; spin++) {
        if (inb(0x3F8 + 5) & 0x20) break;
    }
    outb(0x3F8, (u8)c);
}

static void serial_puts(const char *s)
{
    while (*s) serial_putc(*s++);
}

static void serial_hex(u64 v, int digits)
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; i--)
        serial_putc(hex[(v >> (i * 4)) & 0xF]);
}

static void serial_dec(u64 v)
{
    char buf[24];
    int n = 0;
    if (v == 0) {
        serial_putc('0');
        return;
    }
    while (v) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) serial_putc(buf[--n]);
}

/* ---------------- UEFI 控制台辅助 ---------------- */

static efi_simple_text_output *g_out;

static void con_puts(const char *s)
{
    if (!g_out || !g_out->output_string) return;
    u16 buf[256];
    int n = 0;
    while (s[n] && n < 254) {
        buf[n] = (u16)(u8)s[n];
        n++;
    }
    buf[n] = 0;
    g_out->output_string(g_out, buf);
}

/* 只写串口：完整进度日志 */
static void log(const char *s) { serial_puts(s); }

/* 关键里程碑：优先 UEFI 控制台（OVMF 下 ConOut 同时接图形和串口，只出现一次）；
 * 没有 ConOut 时退回直写串口。 */
static void say(const char *s)
{
    if (g_out && g_out->output_string)
        con_puts(s);
    else
        serial_puts(s);
}

static void log_status(const char *tag, efi_status v)
{
    serial_puts(tag);
    serial_hex(v, 16);
    serial_puts("\r\n");
}

static void log_hex(const char *tag, u64 v, int digits)
{
    serial_puts(tag);
    serial_hex(v, digits);
    serial_puts("\r\n");
}

/* ---------------- 内存/页表/bootinfo ---------------- */

static void copy_bytes(u64 dst, const u8 *src, u64 n)
{
    u8 *d = (u8 *)dst;
    for (u64 i = 0; i < n; i++) d[i] = src[i];
}

static void setup_tables(void)
{
    /* 与 head.asm 相同的恒等映射：PML4 0x1000, PDPT 0x2000, 4 个 PD 0x3000..0x6FFF */
    u64 *pml4 = (u64 *)PAGE_TABLES;
    u64 *pdpt = (u64 *)0x2000;
    for (int i = 0; i < 512; i++) pml4[i] = 0;
    for (int i = 0; i < 512; i++) pdpt[i] = 0;
    pml4[0] = (u64)pdpt | 3;
    for (int p = 0; p < 4; p++) {
        u64 *pd = (u64 *)(0x3000ull + (u64)p * 0x1000ull);
        for (int i = 0; i < 512; i++)
            pd[i] = ((u64)(p * 512 + i) * 0x200000ull) | 0x83;  /* P|RW|PS */
        pdpt[p] = (u64)pd | 3;
    }
}

static void fill_bootinfo(u64 fb_base, u32 width, u32 height, u32 stride_px)
{
    volatile u32 *bi = (volatile u32 *)BOOTINFO_ADDR;
    for (int i = 0; i < 32; i++) bi[i] = 0;
    bi[0] = (u32)(fb_base & 0xFFFFFFFFu);
    bi[1] = (u32)(fb_base >> 32);
    bi[2] = (u32)((u64)stride_px * height * 4u);    /* 帧缓冲字节数 */
    bi[3] = 0;
    bi[4] = width;
    bi[5] = height;
    bi[6] = stride_px;
    bi[7] = 32;
    bi[8] = BOOTINFO_MAGIC;
    bi[9] = 50;                                     /* kernel_lba：EFI 路径不用 */
    bi[10] = 320;                                   /* kernel_sectors */
    bi[11] = 512;                                   /* fs_lba：EFI 路径不用 */
    bi[12] = 256;                                   /* fs_sectors */
    bi[13] = 0;                                     /* part_count */
    bi[22] = 0;
    bi[23] = 3;                                     /* splash_seconds */
    bi[24] = 0;                                     /* flags */
    bi[25] = 0;                                     /* memmap_addr（取到 EFI 内存图后再填） */
    bi[26] = 0;                                     /* memmap_count */
    bi[27] = 0;
    bi[28] = 0;                                     /* env_flags：内核自建 GDT/IDT，ring3 可用 */
    bi[32] = 0;                                     /* rsdp_addr_lo（+128） */
    bi[33] = 0;                                     /* rsdp_addr_hi（+132） */
}

/* 把 EFI 配置表里的 RSDP 物理地址写进 bootinfo +128/+132。
 * 必须在内核 jump 之前调用；地址只做签名检查，完整 checksum/revision
 * 校验由内核 acpi_init() 做（无效时它还会回退传统扫描）。 */
static void setup_rsdp(efi_system_table *st)
{
    volatile u32 *bi = (volatile u32 *)BOOTINFO_ADDR;
    const char *kind = "?";
    u64 rsdp = find_rsdp(st, &kind);

    if (!rsdp) {
        log("[efi] rsdp not found in EFI configuration table\r\n");
        return;
    }
    if (!rsdp_sig_ok(rsdp)) {
        log("[efi] rsdp config table entry bad signature: 0x");
        serial_hex(rsdp, 16);
        serial_puts("\r\n");
        return;
    }
    bi[32] = (u32)rsdp;
    bi[33] = (u32)(rsdp >> 32);
    log("[efi] rsdp source: ");
    log(kind);
    serial_puts("\r\n");
    log("[efi] rsdp=0x");
    serial_hex(rsdp, 16);
    serial_puts("\r\n");
}

/* 把 EFI 内存图里的 EfiConventionalMemory 合并成内核认识的 E820 条目。
 * 内核只把 type==1 的段交给页帧分配器，所以只导出可用段即可。 */
typedef struct {
    u64 base;
    u64 len;
    u32 type;
    u32 attr;
} __attribute__((packed)) e820_entry;

typedef struct {
    u32 type;
    u32 pad;
    u64 physical_start;
    u64 virtual_start;
    u64 number_of_pages;
    u64 attribute;
} __attribute__((packed)) efi_memory_descriptor;

static u32 build_e820(const u8 *map, u64 map_size, u64 desc_size, u64 *usable_bytes)
{
    u32 count = 0;
    u64 total = 0;
    u64 prev_end = 0;
    if (desc_size < sizeof(efi_memory_descriptor)) return 0;
    u64 n = map_size / desc_size;
    for (u64 i = 0; i < n && count < MAX_E820; i++) {
        const efi_memory_descriptor *d = (const efi_memory_descriptor *)(map + i * desc_size);
        if (d->type != EFI_CONVENTIONAL_MEMORY || d->number_of_pages == 0) continue;
        u64 base = d->physical_start;
        u64 len = d->number_of_pages * 4096ull;
        if (count > 0 && base == prev_end) {
            e820_entry *last = (e820_entry *)(MEMMAP_ADDR + (u64)(count - 1) * sizeof(e820_entry));
            last->len += len;
        } else {
            e820_entry *e = (e820_entry *)(MEMMAP_ADDR + (u64)count * sizeof(e820_entry));
            e->base = base;
            e->len = len;
            e->type = 1;                            /* AddressRangeMemory */
            e->attr = 1;
            count++;
        }
        total += len;
        prev_end = base + len;
    }
    *usable_bytes = total;
    return count;
}

/* ---------------- PS/2 键盘重新初始化 ---------------- */

static void ps2_wait_write(void)
{
    for (int i = 0; i < 100000; i++)
        if (!(inb(0x64) & 2)) return;
}

static void ps2_wait_read(void)
{
    for (int i = 0; i < 100000; i++)
        if (inb(0x64) & 1) return;
}

/* 固件的 Ps2KeyboardDxe / SeaBIOS 在交接时可能把键盘关掉（0xAD 或 0xF5）。
 * 内核只处理 IRQ、不会重新使能扫描，所以这里在 ExitBootServices 之后恢复
 * 标准状态：键盘接口使能、IRQ1 使能、键盘时钟使能、扫描码转换、扫描使能。
 */
static void ps2_keyboard_init(void)
{
    ps2_wait_write(); outb(0x64, 0xAE);

    ps2_wait_write(); outb(0x64, 0x20);
    ps2_wait_read();
    u8 cmd = inb(0x60);
    cmd |= 0x01;                /* IRQ1 使能 */
    cmd &= (u8)~0x10;           /* 键盘时钟使能 */
    cmd |= 0x40;                /* 扫描码转换（set 2 -> set 1） */
    ps2_wait_write(); outb(0x64, 0x60);
    ps2_wait_write(); outb(0x60, cmd);

    ps2_wait_write(); outb(0x60, 0xF4);     /* 使能扫描 */
    ps2_wait_read();
    u8 ack = inb(0x60);

    for (int i = 0; i < 16; i++) {          /* 丢掉残留字节 */
        if (!(inb(0x64) & 1)) break;
        (void)inb(0x60);
    }
    serial_puts("[efi] ps2 keyboard: cmd=0x");
    serial_hex(cmd, 2);
    serial_puts(" enable-scan ack=0x");
    serial_hex(ack, 2);
    serial_puts("\r\n");
}

/* ---------------- 跳转内核 ---------------- */

static void __attribute__((noreturn)) jump_to_kernel(void)
{
    __asm__ volatile(
        "cli\n\t"
        "mov %0, %%cr3\n\t"
        "mov %%cr4, %%rax\n\t"
        "or $0x20, %%rax\n\t"           /* PAE */
        "mov %%rax, %%cr4\n\t"
        "mov $0xC0000080, %%ecx\n\t"
        "rdmsr\n\t"
        "or $0x100, %%eax\n\t"          /* LME */
        "wrmsr\n\t"
        "mov %%cr0, %%rax\n\t"
        "mov $0x80000001, %%edx\n\t"
        "or %%rdx, %%rax\n\t"           /* PG | PE */
        "mov %%rax, %%cr0\n\t"
        "mov $0x90000, %%rsp\n\t"
        "xor %%rbp, %%rbp\n\t"
        "mov $0x7000, %%rdi\n\t"        /* bootinfo */
        "mov $0x10000, %%rax\n\t"
        "jmp *%%rax\n\t"
        :
        : "r"(PAGE_TABLES)
        : "rax", "rcx", "rdx", "rdi", "rbp", "memory");
    __builtin_unreachable();
}

/* ---------------- 入口 ---------------- */

EFIAPI u64 EfiMain(void *image_handle, efi_system_table *st)
{
    serial_init();

    if (!st || !st->con_out) {
        serial_puts("[efi] UMDos UEFI loader (P13) start\r\n");
        serial_puts("[efi] no SystemTable/ConOut -> abort\r\n");
        return 0;
    }
    g_out = st->con_out;
    say("[efi] UMDos UEFI loader (P13) start\r\n");

    efi_boot_services *bs = st->boot;
    if (!bs) {
        say("[efi] no BootServices -> abort\r\n");
        return 0;
    }

    /* 关掉固件看门狗，避免长启动被复位 */
    if (bs->set_watchdog_timer)
        bs->set_watchdog_timer(0, 0, 0, 0);

    /* 1) GOP：取帧缓冲，尽量切到 1024x768x32 BGR */
    efi_gop *gop = 0;
    efi_status gs = bs->locate_protocol(&gop_guid, 0, (void **)&gop);
    if (gs != EFI_SUCCESS || !gop) {
        log_status("[efi] GOP not found, status=0x", gs);
        say("[efi] GOP not found -> abort\r\n");
        return 0;
    }
    efi_gop_mode_info *mi = gop->mode ? gop->mode->info : 0;
    if (!mi) {
        say("[efi] GOP has no mode info -> abort\r\n");
        return 0;
    }
    log("[efi] GOP current: ");
    serial_hex(mi->horizontal_resolution, 4);
    serial_putc('x');
    serial_hex(mi->vertical_resolution, 4);
    log(" fmt=");
    serial_hex(mi->pixel_format, 1);
    log(" fb=");
    serial_hex(gop->mode->frame_buffer_base, 8);
    log(" size=");
    serial_hex(gop->mode->frame_buffer_size, 8);
    serial_puts("\r\n");

    /* 优先 1024x768，其次 800x600；像素格式优先 BGRx，保证和内核 gfx 的 0x00RRGGBB 一致 */
    {
        u32 best = 0xFFFFFFFFu;
        int best_score = -1;
        for (u32 m = 0; m < gop->mode->max_mode; m++) {
            efi_gop_mode_info *info = 0;
            u64 info_size = 0;
            if (!gop->query_mode) break;
            if (gop->query_mode(gop, m, &info_size, &info) != EFI_SUCCESS || !info)
                continue;
            int score = 0;
            if (info->horizontal_resolution == 1024 && info->vertical_resolution == 768) score += 100;
            else if (info->horizontal_resolution == 800 && info->vertical_resolution == 600) score += 60;
            else if (info->horizontal_resolution == 640 && info->vertical_resolution == 480) score += 20;
            if (info->pixel_format == 1) score += 10;      /* BGRx */
            if (score > best_score) {
                best_score = score;
                best = m;
            }
        }
        if (best != 0xFFFFFFFFu && best_score >= 60 && gop->set_mode) {
            efi_status rc = gop->set_mode(gop, best);
            log("[efi] GOP SetMode(");
            serial_hex(best, 2);
            log(") -> status ");
            serial_hex(rc, 16);
            serial_puts("\r\n");
            mi = gop->mode->info;
        }
    }
    {
        u32 w = mi->horizontal_resolution;
        u32 h = mi->vertical_resolution;
        u32 stride_px = mi->pixels_per_scan_line;
        u64 fb = gop->mode->frame_buffer_base;
        log("[efi] GOP mode: ");
        serial_hex(w, 4);
        serial_putc('x');
        serial_hex(h, 4);
        log(" stride=");
        serial_hex(stride_px, 4);
        log(" bytes=");
        serial_hex(gop->mode->frame_buffer_size, 8);
        serial_puts("\r\n");
        log_hex("[efi] framebuffer base: 0x", fb, 8);
        if (w < 320 || h < 200 || stride_px < w || mi->pixel_format > 1) {
            say("[efi] GOP mode unusable -> abort\r\n");
            return 0;
        }
        fill_bootinfo(fb, w, h, stride_px);
        setup_rsdp(st);
        say("[efi] GOP ready, loading kernel ...\r\n");
    }

    /* 2) 低端固定内存：0x1000..0x80000（页表/bootinfo/内核/栈）
     *    EFI_ALLOCATE_ADDRESS = 2（0 = AllocateAnyPages，会拿到任意地址）。 */
    {
        u64 addr = LOWMEM_START;
        u64 pages = (LOWMEM_END_ALLOC - LOWMEM_START) / 4096;
        efi_status rc = bs->allocate_pages(2 /* AllocateAddress */, 2 /* EfiLoaderData */,
                                          pages, &addr);
        log("[efi] AllocatePages(0x1000..0x80000, ");
        serial_hex(pages, 2);
        log(" pages) -> status ");
        serial_hex(rc, 16);
        log(" addr=0x");
        serial_hex(addr, 8);
        serial_puts("\r\n");
        if (rc != EFI_SUCCESS || addr != LOWMEM_START) {
            /* 退一步：只申请 0x1000..0x90000（内核栈以内），失败也继续：
             * 这段内存在 OVMF 下是常规内存，ExitBootServices 后归 OS 所有。 */
            addr = LOWMEM_START;
            pages = (0x90000ull - LOWMEM_START) / 4096;
            rc = bs->allocate_pages(2, 2, pages, &addr);
            log("[efi] fallback AllocatePages(0x1000..0x90000) -> status ");
            serial_hex(rc, 16);
            log(" addr=0x");
            serial_hex(addr, 8);
            serial_puts("\r\n");
            if (rc != EFI_SUCCESS)
                log("[efi] warning: fixed low memory not reserved; continuing\r\n");
        }
    }

    /* 3) 内核 + UMDFS 装到约定地址 */
    copy_bytes(KERNEL_ADDR, EFI_KERNEL, sizeof(EFI_KERNEL));
    log("[efi] kernel -> 0x10000 (");
    serial_hex(sizeof(EFI_KERNEL), 5);
    serial_puts(" bytes)\r\n");

    setup_tables();
    log("[efi] identity page tables ready (0x1000..0x6FFF)\r\n");

    /* FS 放在 0x80000；这段在 OVMF 下是常规内存，先拷，ExitBootServices 后不会被回收 */
    copy_bytes(FS_ADDR, EFI_FS, sizeof(EFI_FS));
    log("[efi] umdfs -> 0x80000 (");
    serial_hex(sizeof(EFI_FS), 5);
    serial_puts(" bytes)\r\n");

    log_hex("[efi] bootinfo magic @0x7000 = 0x", BOOTINFO_MAGIC, 8);
    say("[efi] exiting boot services, jump kernel @0x10000\r\n");

    /* 4) ExitBootServices */
    {
        static u8 mmap[32768] __attribute__((aligned(8)));
        u64 map_size = sizeof(mmap);
        u64 map_key = 0;
        u64 desc_size = 0;
        u32 desc_ver = 0;
        efi_status rc = EFI_SUCCESS;

        for (int tries = 0; tries < 4; tries++) {
            map_size = sizeof(mmap);
            rc = bs->get_memory_map(&map_size, mmap, &map_key, &desc_size, &desc_ver);
            if (rc == EFI_BUFFER_TOO_SMALL) {
                log("[efi] memory map too small, retrying\r\n");
                continue;
            }
            if (rc != EFI_SUCCESS) {
                log_status("[efi] GetMemoryMap failed, status=0x", rc);
                return 0;
            }
            {
                u64 usable = 0;
                u32 n = build_e820(mmap, map_size, desc_size, &usable);
                volatile u32 *bi = (volatile u32 *)BOOTINFO_ADDR;
                bi[25] = (u32)MEMMAP_ADDR;
                bi[26] = n;
                log("[efi] e820: ");
                serial_hex(n, 2);
                log(" ranges, usable ");
                serial_dec(usable / 1024);
                serial_puts(" KiB\r\n");
            }
            rc = bs->exit_boot_services(image_handle, map_key);
            if (rc == EFI_SUCCESS) break;
            log_status("[efi] ExitBootServices retry, status=0x", rc);
        }
        if (rc != EFI_SUCCESS) {
            say("[efi] ExitBootServices failed -> abort\r\n");
            return 0;
        }
        log("[efi] ExitBootServices ok, jumping to kernel @0x10000\r\n");
    }

    /* PS/2 键盘交给内核前重新使能；先关中断，避免固件的旧中断处理程序被触发 */
    __asm__ volatile("cli");
    ps2_keyboard_init();

    jump_to_kernel();
}
