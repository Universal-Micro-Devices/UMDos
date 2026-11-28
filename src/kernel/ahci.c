/* ahci.c - AHCI (SATA) 驱动（P16/P17/P18 + 真机修复）
 *
 * 现状（dev.17 之后）：
 *   - PCI 类 01/06/01（兼容 prog-if 0x00 的固件/QEMU）扫描 + ABAR(BAR5)
 *   - GHC.AE -> GHC.HR 复位并等待；端口 COMRESET + PxSSTS.DET 轮询
 *   - 每个 SATA 盘独立命令列表(CLB)/FIS(FB)/命令表(CT)
 *   - IDENTIFY(0xEC) + READ DMA EXT(0x25) + WRITE DMA EXT(0x35) + FLUSH(0xEA)
 *   - 轮询 PxCI 完成位与 PxIS 错误位（PxIS bit28=TFES），不再等 SDBS
 *
 * 说明：head 已建立 0-4GB 2MB 大页恒等映射，所以 BSS 里的结构体地址
 * 就是物理地址，可直接写进 CLB/PRDT；所有结构按 AHCI 要求对齐。
 */
#include "ahci.h"
#include "pci.h"
#include "io.h"
#include "mem.h"

#define HBA_CLB_SIZE 1024
#define HBA_FIS_SIZE 256
#define HBA_CT_SIZE  256
#define SATA_SIG_ATA 0x00000101u

/* HBA 寄存器 */
#define HBA_CAP 0x00
#define HBA_GHC 0x04
#define HBA_PI  0x0C
#define HBA_VS  0x10
#define GHC_AE  0x80000000u
#define GHC_HR  0x00000001u

/* 端口寄存器（相对 0x100 + port*0x80） */
#define PX_CLB   0x00
#define PX_CLBU  0x04
#define PX_FB    0x08
#define PX_FBU   0x0C
#define PX_IS    0x10
#define PX_IE    0x14
#define PX_CMD   0x18
#define PX_TFD   0x20
#define PX_SIG   0x24
#define PX_SSTS  0x28
#define PX_SCTL  0x2C
#define PX_SERR  0x30
#define PX_CI    0x38

#define PXCMD_ST  0x00000001u
#define PXCMD_FRE 0x00000010u
#define PXCMD_FR  0x00004000u
#define PXCMD_CR  0x00008000u

#define PXIS_DHRS 0x00000001u
#define PXIS_PSS  0x00000002u
#define PXIS_DSS  0x00000004u
#define PXIS_SDBS 0x00000008u
#define PXIS_UFS  0x00000010u
#define PXIS_DPS  0x00000020u
#define PXIS_PCS  0x00000040u
/* PxIS 错误位（AHCI 1.3 / QEMU ahci-internal.h 的编号）：
 * OFS=24, INFS=26, IFS=27, HBDS=28, HBFS=29, TFES=30 */
#define PXIS_OFS  0x01000000u
#define PXIS_INFS 0x04000000u
#define PXIS_IFS  0x08000000u
#define PXIS_HBDS 0x10000000u
#define PXIS_HBFS 0x20000000u
#define PXIS_TFES 0x40000000u
#define PXIS_ERR_MASK (PXIS_TFES | PXIS_IFS | PXIS_HBFS | PXIS_HBDS | \
                       PXIS_INFS | PXIS_OFS | PXIS_UFS)
#define TFD_ERR 0x01u
#define TFD_BSY 0x80u

#define SATA_SIG_ATAPI 0xEB140101u
#define SATA_SIG_PM    0x96690101u

/* 超时循环次数：QEMU/TCG 下每次循环约 0.1~1us，取值兼顾真机 */
#define TMO_RESET   2000000u
#define TMO_DET     2000000u
#define TMO_ENGINE  1000000u
#define TMO_CMD     4000000u

typedef struct {
    int used;
    int index;
    u32 port_regs;
    u32 signature;
    u32 sectors;
    u64 capacity;
    char model[41];
    char serial[21];
    u8 id[512] __attribute__((aligned(512)));
    u8 cl[1024] __attribute__((aligned(1024)));
    u8 fis[256] __attribute__((aligned(256)));
    u8 ct[256] __attribute__((aligned(128)));
} ahci_disk_t;

static volatile u8 *g_abar;
static ahci_disk_t g_disks[AHCI_MAX_DISKS];
static int g_ndisks;
static u8 g_bounce[4096] __attribute__((aligned(4096)));

static u32 abar_read(u32 off) { return *(volatile u32 *)(g_abar + off); }
static void abar_write(u32 off, u32 v) { *(volatile u32 *)(g_abar + off) = v; }

static void memset8(void *d, int c, u32 n)
{
    u8 *p = (u8 *)d;
    while (n--) *p++ = (u8)c;
}

static void put_dec(u64 v)
{
    char b[24];
    itou(v, b, 10, 0);
    serial_puts(b);
}

static void put_hex(u32 v)
{
    char b[16];
    itou(v, b, 16, 0);
    serial_puts(b);
}

/* 等待 (reg & mask) == 0 */
static int wait_clr(u32 reg, u32 mask, u32 loops)
{
    for (u32 t = 0; t < loops; t++)
        if (!(abar_read(reg) & mask)) return 0;
    return -1;
}

/* 等待 (reg & mask) == mask */
static int wait_set(u32 reg, u32 mask, u32 loops)
{
    for (u32 t = 0; t < loops; t++)
        if ((abar_read(reg) & mask) == mask) return 0;
    return -1;
}

static int wait_det(u32 pr, u32 loops)
{
    for (u32 t = 0; t < loops; t++)
        if ((abar_read(pr + PX_SSTS) & 0x0Fu) == 0x03u) return 0;
    return -1;
}

/* ---------------- 端口引擎 ---------------- */

static int port_stop(ahci_disk_t *d)
{
    u32 pr = d->port_regs;
    u32 cmd = abar_read(pr + PX_CMD);
    if (!(cmd & PXCMD_ST) && !(cmd & PXCMD_CR)) return 0;
    abar_write(pr + PX_CMD, cmd & ~PXCMD_ST);
    if (wait_clr(pr + PX_CMD, PXCMD_CR, TMO_ENGINE) != 0)
        return -1;
    return 0;
}

static int port_start(ahci_disk_t *d)
{
    u32 pr = d->port_regs;
    u32 cmd;

    /* 完整停两个引擎：先 ST=0（等 CR=0），再 FRE=0（等 FR=0）。
       CLB/FB 只能在引擎关闭时重新编程。 */
    if (port_stop(d) != 0) return -1;
    cmd = abar_read(pr + PX_CMD);
    if (cmd & PXCMD_FRE) {
        abar_write(pr + PX_CMD, cmd & ~PXCMD_FRE);
        if (wait_clr(pr + PX_CMD, PXCMD_FR, TMO_ENGINE) != 0) {
            serial_puts("[kernel] ahci: port FRE clear timeout\n");
            return -1;
        }
    }

    /* CLB 1KB 对齐、FB 256B 对齐；PxIE=0（纯轮询） */
    abar_write(pr + PX_CLB, (u32)(u64)(d->cl));
    abar_write(pr + PX_CLBU, (u32)((u64)(d->cl) >> 32));
    abar_write(pr + PX_FB, (u32)(u64)(d->fis));
    abar_write(pr + PX_FBU, (u32)((u64)(d->fis) >> 32));
    abar_write(pr + PX_IE, 0);
    abar_write(pr + PX_IS, 0xFFFFFFFFu);       /* RW1C：清所有中断 */
    abar_write(pr + PX_SERR, 0xFFFFFFFFu);     /* RW1C：清所有错误 */

    /* AHCI 要求先 FRE=1 且 FR=1，才能置 ST=1。
       QEMU 在 FRE 打开时会回写首个 D2H FIS 并把 PxSIG 置为真实签名；
       所以在 port_start 之前读 PxSIG 只会得到 0xFFFFFFFF。 */
    cmd = abar_read(pr + PX_CMD);
    abar_write(pr + PX_CMD, cmd | PXCMD_FRE);
    if (wait_set(pr + PX_CMD, PXCMD_FR, TMO_ENGINE) != 0) {
        serial_puts("[kernel] ahci: port FRE timeout\n");
        return -1;
    }
    cmd = abar_read(pr + PX_CMD);
    abar_write(pr + PX_CMD, cmd | PXCMD_ST);
    if (wait_set(pr + PX_CMD, PXCMD_ST, TMO_ENGINE) != 0) {
        serial_puts("[kernel] ahci: port ST timeout\n");
        return -1;
    }
    return 0;
}

/* 命令下发前确保端口引擎在跑（端口复位后需要重新拉起） */
static int port_ensure(ahci_disk_t *d)
{
    if (abar_read(d->port_regs + PX_CMD) & PXCMD_ST) return 0;
    return port_start(d);
}

/* COMRESET：真机/热插拔后重新建立链路 */
static int port_reset(ahci_disk_t *d)
{
    u32 pr = d->port_regs;
    port_stop(d);
    abar_write(pr + PX_SCTL, 0x301u);          /* DET=1, IPM=1 */
    for (volatile u32 i = 0; i < 200000u; i++)
        ;
    abar_write(pr + PX_SCTL, 0);
    abar_write(pr + PX_SERR, 0xFFFFFFFFu);
    if (wait_det(pr, TMO_DET) != 0) return -1;
    return 0;
}

/* ---------------- 命令 ---------------- */

/* 命令头布局（AHCI 1.3 表 24）：
 *   0x00 u32 opts = CFL[4:0] | W[6] | PRDTL[31:16]
 *   0x04 u32 PRDBC（HBA 回写）
 *   0x08 u64 CTBA
 *   0x10..0x1F 保留
 * 注意：旧实现把 CTBA 写在 0x00、PRDTL 写在 0x08 —— QEMU 会按 CFL=0
 * 解析，命令直接失效/挂死，这是本次修复的核心。
 */
static int exec_once(ahci_disk_t *d, u8 cmd, u32 lba, u16 count, u8 *data, int write)
{
    u32 pr = d->port_regs;
    u8 *f = d->ct;
    u8 *p;
    u32 opts;
    u64 ctba;
    u32 is;
    int done = 0;
    int errored = 0;
    int has_data;

    if (port_ensure(d) != 0) return -1;

    /* FLUSH CACHE (EXT) 是无数据命令：PRDTL=0、不建 PRDT */
    has_data = (cmd != 0xEA && cmd != 0xE7);

    memset8(d->ct, 0, HBA_CT_SIZE);
    f[0] = 0x27;                        /* H2D Register FIS */
    f[1] = 0x80;                        /* C=1 */
    f[2] = cmd;
    f[3] = 0;                           /* feature low */
    f[4] = (u8)(lba & 0xFF);
    f[5] = (u8)((lba >> 8) & 0xFF);
    f[6] = (u8)((lba >> 16) & 0xFF);
    f[7] = 0x40;                        /* device: LBA 模式 */
    f[8] = (u8)((lba >> 24) & 0xFF);
    f[9] = 0;                           /* lba4/lba5: 盘 < 2TB 时恒 0 */
    f[10] = 0;
    f[11] = 0;                          /* feature high */
    if (has_data && cmd != 0xEC) {      /* IDENTIFY 的 count 字段为 0 */
        f[12] = (u8)(count & 0xFF);
        f[13] = (u8)((count >> 8) & 0xFF);
    }
    f[14] = 0;                          /* ICC */
    f[15] = 0;                          /* control */

    /* PRDT 条目（AHCI 1.3 表 25 / QEMU AHCI_SG）：
     *   0x00 DBA[63:0]；0x08 reserved；0x0C Descriptor Info：
     *   DBC[21:0]=字节数-1，bit31=I（完成时置 PxIS.DHRS）。
     * 注意 DBC 在 0x0C，不在 0x08 —— 放错会让 QEMU 只搬 1 字节。 */
    p = d->ct + 0x80;
    if (has_data) {
        u64 dba = (u64)(u64)data;
        u32 dinfo;
        for (int i = 0; i < 8; i++) p[i] = (u8)((dba >> (8 * i)) & 0xFF);
        p[8] = 0;
        p[9] = 0;
        p[10] = 0;
        p[11] = 0;
        dinfo = ((u32)count * 512u - 1u) | 0x80000000u;
        p[12] = (u8)(dinfo & 0xFF);
        p[13] = (u8)((dinfo >> 8) & 0xFF);
        p[14] = (u8)((dinfo >> 16) & 0xFF);
        p[15] = (u8)((dinfo >> 24) & 0xFF);
    }

    /* 命令头 0 号槽 */
    memset8(d->cl, 0, 32);
    opts = 5u | (has_data ? (1u << 16) : 0u);   /* CFL=5 dwords，PRDTL */
    if (write) opts |= (1u << 6);               /* W=1：H2D 数据（写盘） */
    d->cl[0] = (u8)(opts & 0xFF);
    d->cl[1] = (u8)((opts >> 8) & 0xFF);
    d->cl[2] = (u8)((opts >> 16) & 0xFF);
    d->cl[3] = (u8)((opts >> 24) & 0xFF);
    /* PRDBC = 0（HBA 回写，无需初始化） */
    ctba = (u64)(u64)d->ct;
    for (int i = 0; i < 8; i++) d->cl[8 + i] = (u8)((ctba >> (8 * i)) & 0xFF);

    /* 清中断后再下发 */
    abar_write(pr + PX_IS, 0xFFFFFFFFu);
    abar_write(pr + PX_SERR, 0xFFFFFFFFu);
    abar_write(pr + PX_CI, 0x1u);

    for (u32 t = 0; t < TMO_CMD; t++) {
        is = abar_read(pr + PX_IS);
        if (is & PXIS_ERR_MASK) {
            errored = 1;
            break;
        }
        if (!(abar_read(pr + PX_CI) & 0x1u)) {
            done = 1;
            break;
        }
    }

    is = abar_read(pr + PX_IS);
    abar_write(pr + PX_IS, is);         /* 清掉已置位的中断 */
    abar_write(pr + PX_SERR, 0xFFFFFFFFu);

    if (!done) {
        if (errored || (is & PXIS_ERR_MASK)) {
            serial_puts("[kernel] ahci: cmd error is=0x");
            put_hex(is);
            serial_puts(" tfd=0x");
            put_hex(abar_read(pr + PX_TFD));
            serial_puts("\n");
            return -2;
        }
        serial_puts("[kernel] ahci: cmd timeout is=0x");
        put_hex(is);
        serial_puts("\n");
        return -3;
    }
    if (is & PXIS_ERR_MASK) {
        serial_puts("[kernel] ahci: cmd error is=0x");
        put_hex(is);
        serial_puts(" tfd=0x");
        put_hex(abar_read(pr + PX_TFD));
        serial_puts("\n");
        return -2;
    }
    if (abar_read(pr + PX_TFD) & TFD_ERR) {
        serial_puts("[kernel] ahci: taskfile err tfd=0x");
        put_hex(abar_read(pr + PX_TFD));
        serial_puts("\n");
        return -2;
    }
    if (abar_read(pr + PX_TFD) & TFD_BSY) return -4;
    return 0;
}

/* 统一的扇区读写：<4KB 时走对齐 bounce，避免非对齐 DMA 地址 */
static int disk_xfer(ahci_disk_t *d, u8 cmd, u32 lba, u16 count, void *buf, int write)
{
    u32 bytes;
    int bounce;

    if (!d || !d->used || !g_abar) return -1;
    if (count > 255) return -1;
    if (count == 0 && cmd != 0xEA && cmd != 0xE7) return -1;

    bytes = (u32)count * 512u;
    bounce = (bytes <= sizeof(g_bounce));

    if (bounce) {
        int rc;
        if (write && bytes) memcpy(g_bounce, buf, bytes);
        rc = exec_once(d, cmd, lba, count, g_bounce, write);
        if (rc == 0 && !write && bytes) memcpy(buf, g_bounce, bytes);
        return rc;
    }
    return exec_once(d, cmd, lba, count, (u8 *)buf, write);
}

static int disk_cmd(ahci_disk_t *d, u8 cmd, u32 lba, u16 count, void *buf, int write)
{
    int rc = disk_xfer(d, cmd, lba, count, buf, write);
    if (rc == 0) return 0;
    serial_puts("[kernel] ahci: port reset (cmd error 0x");
    put_hex(cmd);
    serial_puts(")\n");
    if (port_reset(d) != 0) return rc;
    return disk_xfer(d, cmd, lba, count, buf, write);
}

static int disk_identify(ahci_disk_t *d)
{
    int m;
    u64 cap;

    if (disk_cmd(d, 0xEC, 0, 1, d->id, 0) != 0) return -1;

    m = 0;
    for (int w = 27; w <= 46 && m < 40; w++) {
        d->model[m++] = (char)d->id[w * 2 + 1];
        d->model[m++] = (char)d->id[w * 2];
    }
    while (m > 0 && (d->model[m - 1] == ' ' || d->model[m - 1] == 0)) m--;
    d->model[m] = 0;

    m = 0;
    for (int w = 10; w <= 19 && m < 20; w++) {
        d->serial[m++] = (char)d->id[w * 2 + 1];
        d->serial[m++] = (char)d->id[w * 2];
    }
    while (m > 0 && (d->serial[m - 1] == ' ' || d->serial[m - 1] == 0)) m--;
    d->serial[m] = 0;

    /* 优先 LBA48（word 100..103），否则退回 word 60/61 */
    cap = (u64)d->id[200] | ((u64)d->id[201] << 8) |
          ((u64)d->id[202] << 16) | ((u64)d->id[203] << 24) |
          ((u64)d->id[204] << 32) | ((u64)d->id[205] << 40) |
          ((u64)d->id[206] << 48) | ((u64)d->id[207] << 56);
    if (!cap)
        cap = (u64)d->id[120] | ((u64)d->id[121] << 8) |
              ((u64)d->id[122] << 16) | ((u64)d->id[123] << 24);
    if (cap > 0xFFFFFFFFull) cap = 0xFFFFFFFFull;
    d->capacity = cap;
    d->sectors = (u32)cap;
    return d->sectors ? 0 : -1;
}

/* ---------------- HBA / 端口初始化 ---------------- */

static int hba_reset(void)
{
    u32 ghc = abar_read(HBA_GHC);
    if (!(ghc & GHC_AE)) {
        abar_write(HBA_GHC, ghc | GHC_AE);
        ghc = abar_read(HBA_GHC);
    }
    abar_write(HBA_GHC, ghc | GHC_HR);
    if (wait_clr(HBA_GHC, GHC_HR, TMO_RESET) != 0) {
        serial_puts("[kernel] ahci: HBA reset timeout\n");
        return -1;
    }
    return 0;
}

static int port_probe(int p)
{
    ahci_disk_t *d;
    u32 pr = 0x100u + (u32)p * 0x80u;
    u32 sig, ssts, det;

    if (g_ndisks >= AHCI_MAX_DISKS) return 0;

    d = &g_disks[g_ndisks];
    d->port_regs = pr;
    d->used = 0;

    /* 空端口 DET=0 直接跳过：不要对空端口做 COMRESET/长等待，
       否则 5 个空端口会把启动拖慢十几秒。 */
    ssts = abar_read(pr + PX_SSTS);
    det = ssts & 0x0Fu;
    if (det == 0) {
        if (wait_det(pr, 50000u) != 0) {        /* 给真机上电/链路训练一点时间 */
            serial_puts("[kernel] ahci: port");
            put_dec((u64)p);
            serial_puts(" no device\n");
            return 0;
        }
        ssts = abar_read(pr + PX_SSTS);
        det = ssts & 0x0Fu;
    } else if (det != 3) {
        if (wait_det(pr, TMO_DET) != 0) {
            d->used = 1;
            if (port_reset(d) != 0) {
                serial_puts("[kernel] ahci: port");
                put_dec((u64)p);
                serial_puts(" no device\n");
                return 0;
            }
        }
    }

    if (det != 3) {
        serial_puts("[kernel] ahci: port");
        put_dec((u64)p);
        serial_puts(" link down\n");
        return 0;
    }

    d->used = 1;
    d->index = g_ndisks;
    memset8(d->cl, 0, HBA_CLB_SIZE);
    memset8(d->fis, 0, HBA_FIS_SIZE);
    memset8(d->ct, 0, HBA_CT_SIZE);
    memset8(d->id, 0, sizeof(d->id));

    if (port_start(d) != 0) {
        serial_puts("[kernel] ahci: port");
        put_dec((u64)p);
        serial_puts(" engine start failed\n");
        d->used = 0;
        return 0;
    }

    /* PxSIG 只有在 FIS RX 引擎(FRE)起来后才有效：QEMU 会在这一步回写
       首个 D2H FIS 并设置签名（HBA 复位后初值是 0xFFFFFFFF）。 */
    sig = abar_read(pr + PX_SIG);
    if (sig == 0xFFFFFFFFu) {
        serial_puts("[kernel] ahci: port");
        put_dec((u64)p);
        serial_puts(" sig unset, COMRESET\n");
        if (port_reset(d) == 0) {
            (void)port_start(d);
            sig = abar_read(pr + PX_SIG);
        }
    }

    ssts = abar_read(pr + PX_SSTS);
    serial_puts("[kernel] ahci: port");
    put_dec((u64)p);
    serial_puts(" ssts=0x");
    put_hex(ssts);
    serial_puts(" sig=0x");
    put_hex(sig);

    if (sig == SATA_SIG_ATAPI) {
        serial_puts(" (ATAPI, skipped)\n");
        port_stop(d);
        d->used = 0;
        return 0;
    }
    if (sig == SATA_SIG_PM) {
        serial_puts(" (port multiplier, skipped)\n");
        port_stop(d);
        d->used = 0;
        return 0;
    }
    if (sig != SATA_SIG_ATA) {
        serial_puts(" (not SATA disk, skipped)\n");
        port_stop(d);
        d->used = 0;
        return 0;
    }
    serial_puts("\n");

    d->signature = sig;
    if (disk_identify(d) != 0) {
        serial_puts("[kernel] ahci: port");
        put_dec((u64)p);
        serial_puts(" identify failed\n");
        port_stop(d);
        d->used = 0;
        return 0;
    }

    serial_puts("[kernel] ahci: disk");
    put_dec((u64)g_ndisks);
    serial_puts(" model=\"");
    serial_puts(d->model);
    serial_puts("\" sectors=");
    put_dec((u64)d->sectors);
    serial_puts(" serial=\"");
    serial_puts(d->serial);
    serial_puts("\"\n");
    g_ndisks++;
    return 1;
}

int ahci_init(void)
{
    pci_dev_t dev;
    u32 bar, cap, pi, vs;

    g_ndisks = 0;
    g_abar = 0;
    for (int i = 0; i < AHCI_MAX_DISKS; i++) g_disks[i].used = 0;

    if (pci_find_ahci(&dev) != 0) {
        serial_puts("[kernel] ahci: controller not found (PCI 01/06/01)\n");
        return 0;
    }
    serial_puts("[kernel] ahci: pci ");
    put_dec((u64)dev.bus);
    serial_puts(":");
    put_dec((u64)dev.dev);
    serial_puts(".");
    put_dec((u64)dev.func);
    serial_puts(" vid=0x");
    put_hex(dev.vendor);
    serial_puts(" did=0x");
    put_hex(dev.device);
    serial_puts(" class=0x");
    put_hex(((u32)dev.cls << 16) | ((u32)dev.sub << 8) | dev.prog_if);
    serial_puts(" bar5=0x");
    put_hex(dev.bar5);
    serial_puts("\n");

    pci_enable(dev.bus, dev.dev, dev.func);

    /* BAR5 重新读一遍，确认是 32 位内存 BAR 且已由固件分配 */
    bar = pci_read32(dev.bus, dev.dev, dev.func, 0x24);
    if (bar & 0x1u) {
        serial_puts("[kernel] ahci: BAR5 is I/O space, unsupported\n");
        return 0;
    }
    if ((bar & 0x6u) == 0x4u) {
        u32 hi = pci_read32(dev.bus, dev.dev, dev.func, 0x28);
        if (hi) {
            serial_puts("[kernel] ahci: BAR5 above 4GB, unsupported\n");
            return 0;
        }
    }
    g_abar = (volatile u8 *)(u64)(bar & ~0xFu);
    if (!g_abar) {
        serial_puts("[kernel] ahci: BAR5 unassigned\n");
        return 0;
    }

    cap = abar_read(HBA_CAP);
    if (cap == 0xFFFFFFFFu || cap == 0) {
        serial_puts("[kernel] ahci: ABAR not decoding (cap=0x");
        put_hex(cap);
        serial_puts(")\n");
        g_abar = 0;
        return 0;
    }
    vs = abar_read(HBA_VS);
    serial_puts("[kernel] ahci: cap=0x");
    put_hex(cap);
    serial_puts(" vs=0x");
    put_hex(vs);
    serial_puts(" pi=0x");
    put_hex(abar_read(HBA_PI));
    serial_puts("\n");

    if (hba_reset() != 0) {
        g_abar = 0;
        return 0;
    }

    /* 复位后端口需要一点时间恢复 DET=3；QEMU 是即时的，真机给 1s */
    for (u32 t = 0; t < 200000u; t++) {
        int any = 0;
        pi = abar_read(HBA_PI);
        for (int p = 0; p < 32; p++)
            if ((pi & (1u << p)) &&
                ((abar_read(0x100u + (u32)p * 0x80u + PX_SSTS) & 0x0Fu) == 3))
                any = 1;
        if (any) break;
    }

    pi = abar_read(HBA_PI);
    if (!pi) pi = 0x3Fu;                 /* 有些固件 PI=0，退回前 6 端口 */
    for (int p = 0; p < 32; p++) {
        if (!(pi & (1u << p))) continue;
        port_probe(p);
    }
    return g_ndisks;
}

int ahci_disk_count(void) { return g_ndisks; }
int ahci_present(void) { return g_ndisks > 0; }

u32 ahci_disk_sectors(int idx)
{
    return (idx >= 0 && idx < g_ndisks) ? g_disks[idx].sectors : 0;
}

const char *ahci_disk_model(int idx)
{
    return (idx >= 0 && idx < g_ndisks) ? g_disks[idx].model : "";
}

int ahci_disk_read(int idx, u32 lba, u8 count, void *buf)
{
    if (idx < 0 || idx >= g_ndisks) return -1;
    if (count == 0) return -1;
    return disk_cmd(&g_disks[idx], 0x25, lba, count, buf, 0);
}

int ahci_disk_write(int idx, u32 lba, u8 count, const void *buf)
{
    if (idx < 0 || idx >= g_ndisks) return -1;
    if (count == 0) return -1;
    return disk_cmd(&g_disks[idx], 0x35, lba, count, (void *)(u64)buf, 1);
}

int ahci_disk_flush(int idx)
{
    if (idx < 0 || idx >= g_ndisks) return -1;
    return disk_cmd(&g_disks[idx], 0xEA, 0, 0, 0, 0);
}

/* ---------------- 自检 ---------------- */

int ahci_selftest(void)
{
    if (!g_ndisks) {
        serial_puts("[kernel] ahci: not found, ATA PIO fallback\n");
        return 0;
    }

    int all_ok = 1;
    for (int i = 0; i < g_ndisks; i++) {
        u8 a[512], b[512];
        u32 n = g_disks[i].sectors;
        int rc;
        int ok;

        serial_puts("[kernel] ahci: disk");
        put_dec((u64)i);
        serial_puts(" model=\"");
        serial_puts(g_disks[i].model);
        serial_puts("\" sectors=");
        put_dec((u64)n);
        serial_puts("\n");

        rc = ahci_disk_read(i, 0, 1, a);
        ok = (rc == 0);
        if (ok) {
            rc = ahci_disk_read(i, 0, 1, b);
            ok = (rc == 0) && memcmp(a, b, 512) == 0;
        }
        /* 全 0xFF 通常意味着 DMA 根本没落地（ABAR/PRDT 错） */
        if (ok) {
            int allff = 1;
            for (int k = 0; k < 512; k++) if (a[k] != 0xFF) { allff = 0; break; }
            if (allff) ok = 0;
        }
        serial_puts("[kernel] ahci: disk");
        put_dec((u64)i);
        if (ok) {
            serial_puts(" read ok");
            if (a[510] == 0x55 && a[511] == 0xAA) serial_puts(" (lba0 boot sig)");
            serial_puts("\n");
        } else {
            serial_puts(" read FAILED rc=");
            put_dec((u64)(rc < 0 ? (u64)(-rc) : (u64)rc));
            serial_puts("\n");
            all_ok = 0;
        }

        /* 写读回环：盘尾扇区，先备份原内容，验证后写回 */
        if (n > 1024) {
            u32 lba = n - 1u;
            u8 orig[512], wr[512], rd[512];
            int wok = (ahci_disk_read(i, lba, 1, orig) == 0);
            for (int k = 0; k < 512; k++) wr[k] = (u8)(k * 7 + 3 + i);
            if (wok && ahci_disk_write(i, lba, 1, wr) != 0) wok = 0;
            if (wok && ahci_disk_read(i, lba, 1, rd) != 0) wok = 0;
            if (wok && memcmp(wr, rd, 512) != 0) wok = 0;
            /* 恢复原内容并 flush */
            if (wok && ahci_disk_write(i, lba, 1, orig) != 0) wok = 0;
            (void)ahci_disk_flush(i);
            serial_puts("[kernel] ahci: disk");
            put_dec((u64)i);
            serial_puts(wok ? " write/read ok (lba " : " write/read FAILED (lba ");
            put_dec((u64)lba);
            serial_puts(")\n");
            if (!wok) all_ok = 0;
        }

        /* 越界 LBA：AHCI 应报任务文件错误而不是挂死 */
        if (n) {
            u8 tmp[512];
            int bad = ahci_disk_read(i, n + 16u, 1, tmp);
            int rc2, ok2;
            serial_puts("[kernel] ahci: disk");
            put_dec((u64)i);
            serial_puts(bad ? " range check ok\n" : " range check FAILED\n");
            if (!bad) all_ok = 0;

            rc2 = ahci_disk_read(i, 0, 1, tmp);
            ok2 = (rc2 == 0) && memcmp(tmp, a, 512) == 0;
            serial_puts("[kernel] ahci: disk");
            put_dec((u64)i);
            serial_puts(ok2 ? " recheck ok\n" : " recheck FAILED\n");
            if (!ok2) all_ok = 0;
        }
    }
    return all_ok ? 0 : -1;
}
