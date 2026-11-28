/* smp.c - SMP 启动（P15，P17 修正到真机可跑）
 *
 * 流程（逻辑 CPU > 1 时）：
 *   1. 从 MADT 取 LAPIC ID 列表，并读取 MADT 的 Local APIC Address
 *      （不能写死 0xFEE00000；head.asm 已建 0..4GB 恒等映射，MMIO 可直接访问）；
 *   2. 把 AP 跳板拷到 0x8000，信息块写 0x8F00
 *      （cpu_index / ap_entry / stack_top / pml4 / 内核 GDTR / 内核 IDTR）；
 *   3. 为每个 AP 分配 16KB 内核栈，并在 BSP 侧预先建好该 CPU 的
 *      “主线程”和内核线程（每 CPU 就绪队列，避免 AP 启动时抢线程表）；
 *   4. 逐个 AP 发 INIT-SIPI-SIPI，每发一条 IPI 都等 ICR 的 delivery status
 *      清零；发完等 AP 置 online（PIT 计时 1s 超时）；
 *   5. 失败时打印原因并继续单核（或已启动的 CPU）启动，绝不空转等待。
 *
 * 单 CPU（模拟器/单核 QEMU）时跳过 AP 启动，只打印 BSP。
 */
#include "smp.h"
#include "percpu.h"
#include "acpi.h"
#include "io.h"
#include "mem.h"
#include "spinlock.h"
#include "smptramp.h"
#include "task.h"
#include "gdt.h"
#include "idt.h"

#define LAPIC_DEFAULT_BASE   0xFEE00000ull
#define LAPIC_BASE_MSR       0x0000001Bu
#define LAPIC_BASE_MSR_EN    0x00000800ull   /* bit11: APIC 全局使能 */
#define LAPIC_BASE_MSR_X2    0x00000400ull   /* bit10: x2APIC 使能 */

#define LAPIC_TPR            0x080u
#define LAPIC_SVR            0x0F0u
#define LAPIC_ICR_LO         0x300u
#define LAPIC_ICR_HI         0x310u
#define LAPIC_ICR_BUSY       0x00001000u     /* delivery status */
#define LAPIC_ICR_INIT       0x0000C500u     /* INIT, level assert */
#define LAPIC_ICR_SIPI       0x00004600u     /* start-up IPI, level assert */

#define TRAMP_ADDR           0x8000u
#define INFO_ADDR            0x8F00u
#define INFO_CPU             0x00u           /* u32 cpu_index */
#define INFO_APICID          0x04u           /* u32 apic_id */
#define INFO_ENTRY           0x08u           /* u64 ap_entry */
#define INFO_STACK           0x10u           /* u64 stack_top */
#define INFO_PML4            0x18u           /* u64 pml4 */
#define INFO_GDT             0x20u           /* u64 内核 GDTR 地址 */
#define INFO_IDT             0x28u           /* u64 内核 IDTR 地址 */

#define KERNEL_PML4          0x1000ull
#define AP_STACK_SIZE        16384u
#define AP_ONLINE_TIMEOUT_MS 1000u
#define PIT_HZ               1193182u

static u64 g_lapic_base;
static volatile u32 g_aps_online;

/* ---------------- CPUID / MSR ---------------- */
static inline u64 rdmsr64(u32 msr)
{
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}

static inline void wrmsr64(u32 msr, u64 v)
{
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((u32)v), "d"((u32)(v >> 32)));
}

/* ---------------- LAPIC MMIO ---------------- */
static volatile u32 *lapic(u32 off)
{
    return (volatile u32 *)(g_lapic_base + (u64)off);
}

static u32 lapic_read(u32 off) { return *lapic(off); }
static void lapic_write(u32 off, u32 v) { *lapic(off) = v; }

/* 选 LAPIC 基址：MADT 优先，其次 IA32_APIC_BASE，最后规范默认值 */
static void lapic_global_init(void)
{
    u64 msr = rdmsr64(LAPIC_BASE_MSR);
    u64 cur = msr & 0xFFFFF000ull;
    u64 base = acpi_info()->lapic_base;

    if (base < 0x1000ull || base >= 0x100000000ull)
        base = cur >= 0x1000ull ? cur : LAPIC_DEFAULT_BASE;
    g_lapic_base = base;

    /* 保持 xAPIC MMIO 模式（清 x2APIC），确保 APIC 全局使能 */
    u64 want = base | LAPIC_BASE_MSR_EN;
    if ((msr & 0xFFFFF000ull) != base ||
        !(msr & LAPIC_BASE_MSR_EN) || (msr & LAPIC_BASE_MSR_X2))
        wrmsr64(LAPIC_BASE_MSR, want);
}

/* 每个 CPU（含 BSP）都要打开自己的 LAPIC：TPR=0，SVR 软件使能 */
static void lapic_enable_this_cpu(void)
{
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_SVR, 0x1FFu);      /* bit8 使能 + 伪中断向量 0xFF */
}

/* 等 ICR 发送完成；超过预算返回 -1（不能死等） */
static int lapic_wait_idle(u32 budget)
{
    while (lapic_read(LAPIC_ICR_LO) & LAPIC_ICR_BUSY) {
        if (--budget == 0) return -1;
        __asm__ volatile("pause");
    }
    return 0;
}

static int lapic_send(u32 apic_id, u32 icr)
{
    if (lapic_wait_idle(2000000u) != 0) return -1;
    lapic_write(LAPIC_ICR_HI, (apic_id & 0xFFu) << 24);
    lapic_write(LAPIC_ICR_LO, icr);
    return lapic_wait_idle(2000000u);
}

/* ---------------- PIT 计时（不依赖中断） ----------------
 * channel 0 由 irq_init() 配成 100Hz 方波，计数器以 1.193182MHz 递减；
 * 用 latch 命令读回当前计数，按“向下计数”累计差值即可实现毫秒级延时。
 * 这样 AP 上线等待有确定上界，不会因为 AP 没起来而卡死 BSP。 */
static u16 pit_counter(void)
{
    outb(0x43, 0x00);                    /* latch channel 0 */
    u8 lo = inb(0x40);
    u8 hi = inb(0x40);
    return (u16)(lo | ((u16)hi << 8));
}

static void pit_delay_ticks(u32 ticks)
{
    u16 last = pit_counter();
    u64 acc = 0;
    u32 guard = 0;
    while (acc < ticks) {
        u16 now = pit_counter();
        acc += (u16)(last - now);
        last = now;
        if (++guard > 4000000u) break;   /* PIT 不计数时的兜底 */
        __asm__ volatile("pause");
    }
}

static void delay_us(u32 us)
{
    u64 t = ((u64)us * PIT_HZ) / 1000000ull;
    if (!t) t = 1;
    pit_delay_ticks((u32)t);
}

static void delay_ms(u32 ms)
{
    delay_us(ms * 1000u);
}

static int wait_ap_online(u32 slot)
{
    cpu_t *c = percpu_slot(slot);
    if (!c) return -1;

    const u64 need = (u64)AP_ONLINE_TIMEOUT_MS * PIT_HZ / 1000ull;
    u16 last = pit_counter();
    u64 acc = 0;
    u32 guard = 0;

    while (!c->online) {
        u16 now = pit_counter();
        acc += (u16)(last - now);
        last = now;
        if (acc >= need) break;
        if (++guard > 20000000u) break;
        __asm__ volatile("pause");
    }
    return c->online ? 0 : -1;
}

/* ---------------- AP 入口与 AP 内核线程 ---------------- */
static void ap_kthread(void)
{
    task_t *t = task_current();
    const char *nm = t ? t->name : "?";
    u32 cpu = cpu_index();

    for (int i = 0; i < 3; i++) {
        char line[80], *p = line;       /* 整行拼好再输出：多核不插字符 */
        p = kputs(p, "[kthread] ");
        p = kputs(p, nm);
        p = kputs(p, " cpu=");
        p = itou((u64)cpu, p, 10, 0);
        p = kputs(p, " apic=");
        p = itou((u64)cpu_id(), p, 10, 0);
        p = kputs(p, " running\n");
        serial_puts(line);
        for (volatile u64 j = 0; j < 400000; j++)
            ;
        sched_yield();
    }
    {
        char line[64], *p = line;
        p = kputs(p, "[kthread] ");
        p = kputs(p, nm);
        p = kputs(p, " done\n");
        serial_puts(line);
    }
    task_exit(0);
}

/* 由 0x8000 的跳板在长模式下 jmp 进来：RDI = cpu_index，IF=0，栈已换好 */
void ap_entry(u32 cpu_slot)
{
    u32 apic = cpu_id();
    cpu_t *c = percpu_slot(cpu_slot);

    if (!c || cpu_slot == 0) {           /* 信息块坏了：停住这个 AP，不动 BSP */
        serial_puts("[kernel] smp: AP entry with bad cpu index, parked\n");
        for (;;) hlt();
    }

    c->apic_id = apic;                   /* 以 CPUID 为准，保证 cpu_self() 命中 */
    c->index = cpu_slot;
    lapic_enable_this_cpu();
    __sync_synchronize();
    c->online = 1;
    __sync_fetch_and_add(&g_aps_online, 1);

    {
        char line[64], *p = line;
        p = kputs(p, "[kernel] smp: AP online idx=");
        p = itou((u64)cpu_slot, p, 10, 0);
        p = kputs(p, " apic=");
        p = itou((u64)apic, p, 10, 0);
        p = kputs(p, "\n");
        serial_puts(line);
    }

    sched_ap_main(cpu_slot);             /* 跑本 CPU 自己的就绪队列，不返回 */
}

/* ---------------- AP 线程命名 ---------------- */
static void ap_thread_name(char *dst, u32 cap, u32 slot)
{
    const char *base = "kthreadAP";
    u32 i = 0;
    while (base[i] && i + 1 < cap) { dst[i] = base[i]; i++; }
    if (slot > 1 && i + 1 < cap) {
        char num[8];
        itou((u64)slot, num, 10, 0);
        for (u32 k = 0; num[k] && i + 1 < cap; k++) dst[i++] = num[k];
    }
    dst[i] = 0;
}

/* ---------------- 单个 AP 的启动 ---------------- */
static int smp_start_ap(u32 slot, u32 apic_id)
{
    cpu_t *c = percpu_slot(slot);
    if (!c) return -1;

    /* 1) AP 内核栈（head.asm 的 0..4GB 恒等映射让 AP 直接能用） */
    u8 *stk = (u8 *)kmalloc(AP_STACK_SIZE);
    if (!stk) {
        serial_puts("[kernel] smp: AP stack alloc failed, AP bring-up aborted\n");
        return -1;
    }
    percpu_boot_ap(slot, apic_id, (u64)(u64)(stk + AP_STACK_SIZE));

    /* 2) 预先在 BSP 侧建好该 CPU 的主线程 + 内核线程（每 CPU 就绪队列） */
    char nm[12];
    ap_thread_name(nm, sizeof(nm), slot);
    if (sched_register_cpu(slot, "ap-idle", c->stack_top) < 0 ||
        task_create_on(slot, nm, ap_kthread) < 0) {
        serial_puts("[kernel] smp: task table full for AP, AP bring-up aborted\n");
        sched_cpu_failed(slot);
        return -1;
    }

    /* 3) 信息块：写完加 mfence，再发 IPI */
    *(volatile u32 *)(u64)(INFO_ADDR + INFO_CPU)    = slot;
    *(volatile u32 *)(u64)(INFO_ADDR + INFO_APICID) = apic_id;
    *(volatile u64 *)(u64)(INFO_ADDR + INFO_ENTRY)  = (u64)(void *)ap_entry;
    *(volatile u64 *)(u64)(INFO_ADDR + INFO_STACK)  = c->stack_top;
    *(volatile u64 *)(u64)(INFO_ADDR + INFO_PML4)   = KERNEL_PML4;
    *(volatile u64 *)(u64)(INFO_ADDR + INFO_GDT)    = gdt_desc_addr();
    *(volatile u64 *)(u64)(INFO_ADDR + INFO_IDT)    = idt_desc_addr();
    __sync_synchronize();

    /* 4) INIT-SIPI-SIPI，每条 IPI 后都等 ICR delivery status 清零 */
    {
        char line[80], *p = line;
        p = kputs(p, "[kernel] smp: INIT-SIPI-SIPI -> apic=");
        p = itou((u64)apic_id, p, 10, 0);
        p = kputs(p, " idx=");
        p = itou((u64)slot, p, 10, 0);
        p = kputs(p, "\n");
        serial_puts(line);
    }

    int rc = lapic_send(apic_id, LAPIC_ICR_INIT);
    if (rc == 0) {
        delay_ms(10);                                  /* INIT 后至少 10ms */
        rc = lapic_send(apic_id, LAPIC_ICR_SIPI | (TRAMP_ADDR >> 12));
    }
    if (rc == 0) {
        delay_us(200);
        rc = lapic_send(apic_id, LAPIC_ICR_SIPI | (TRAMP_ADDR >> 12));
    }
    if (rc != 0) {
        serial_puts("[kernel] smp: ICR delivery status stuck (no LAPIC?), AP aborted\n");
        sched_cpu_failed(slot);
        return -1;
    }

    /* 5) 等 AP 报到：有界超时，失败打印原因后继续启动 */
    if (wait_ap_online(slot) != 0) {
        char line[96], *p = line;
        p = kputs(p, "[kernel] smp: AP timeout after ");
        p = itou((u64)AP_ONLINE_TIMEOUT_MS, p, 10, 0);
        p = kputs(p, " ms, continuing without it\n");
        serial_puts(line);
        sched_cpu_failed(slot);
        return -1;
    }
    return 0;
}

int smp_init(void)
{
    u32 logical = cpu_logical_count();
    u32 ids[8];
    u32 n = acpi_lapic_ids(ids, 8);

    serial_puts("[kernel] smp: madt lapic=");
    {
        char b[16];
        itou((u64)n, b, 10, 0);
        serial_puts(b);
        serial_puts(" logical=");
        itou((u64)logical, b, 10, 0);
        serial_puts(b);
        serial_puts(" lapic_base=0x");
        itou((u64)acpi_info()->lapic_base, b, 16, 0);
        serial_puts(b);
    }
    serial_puts("\n");

    if (logical <= 1 || n <= 1) {
        serial_puts("[kernel] smp: BSP only, AP bring-up skipped\n");
        return 0;
    }

    /* AP 的线程要挂进每 CPU 就绪队列，调度器必须先初始化好 */
    if (!task_current()) {
        serial_puts("[kernel] smp: scheduler not ready, AP bring-up skipped\n");
        return -1;
    }

    lapic_global_init();
    lapic_enable_this_cpu();

    serial_puts("[kernel] smp: apic base=0x");
    {
        char b[24];
        itou(g_lapic_base, b, 16, 0);
        serial_puts(b);
    }
    serial_puts(" (xapic mmio)\n");

    /* 跳板拷到 0x8000：低 1MB 已被 mem.c 预留，不会和堆/FS 冲突 */
    memcpy((void *)(u64)TRAMP_ADDR, smp_tramp_blob, smp_tramp_len);
    __sync_synchronize();

    u32 bsp = cpu_id();
    u32 slot = 1;
    u32 started = 0;

    for (u32 i = 0; i < n && slot < MAX_CPUS; i++) {
        if (ids[i] == bsp) continue;          /* 跳过 BSP 自己 */
        if (smp_start_ap(slot, ids[i]) != 0)
            break;                            /* 失败即停：不再碰信息块，避免迟到 AP 读错 */
        started++;
        slot++;
    }

    if (started + 1 < logical)
        serial_puts("[kernel] smp: degraded, running with fewer CPUs\n");

    {
        char line[96], *p = line;
        p = kputs(p, "[kernel] smp: ");
        p = itou((u64)(started + 1), p, 10, 0);
        p = kputs(p, "/");
        p = itou((u64)logical, p, 10, 0);
        p = kputs(p, " CPU online, per-cpu runqueue active\n");
        serial_puts(line);
    }

    return started ? 0 : -1;
}

u32 smp_started_aps(void) { return g_aps_online; }

int smp_selftest(void)
{
    spinlock_t lk;
    spin_init(&lk);
    volatile u32 v = 0;
    for (int i = 0; i < 1000; i++) {
        u64 f = irq_save();
        spin_lock(&lk);
        v++;
        spin_unlock(&lk);
        irq_restore(f);
    }
    int ok = (v == 1000);
    serial_puts(ok ? "[kernel] smp selftest: spinlock/bsp ok\n"
                   : "[kernel] smp selftest: FAILED\n");
    return ok ? 0 : -1;
}
