/* proc.c - 进程控制块、fork 雏形、/proc 生成（P10/P19）
 *
 * 现状：
 *   - 每个进程有独立 PCB 与 fd 表（fd 表通过 kmalloc 分配，32 项）；
 *   - 内核本身是 0 号进程，演示线程挂在其下；
 *   - fork() 克隆 PCB 与 fd 表，子进程进入 READY（用户态抢占调度留到 P11）；
 *   - /proc 是 VFS 里的只读虚拟目录：
 *       cpuinfo / meminfo / uptime / version / ps / tasks / mounts。
 */
#include "proc.h"
#include "io.h"
#include "mem.h"
#include "task.h"
#include "irq.h"
#include "version.h"

static proc_t g_procs[PROC_MAX];
static proc_t *g_cur;
static u32 g_next_pid = 1;

static u32 slen(const char *s)
{
    u32 n = 0;
    while (s[n]) n++;
    return n;
}

static void sset(char *dst, const char *src, u32 cap)
{
    u32 i = 0;
    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static char *append(char *p, char *end, const char *s)
{
    while (*s && p < end) *p++ = *s++;
    return p;
}

static char *append_num(char *p, char *end, u64 v, int base)
{
    char tmp[24];
    int n = 0;
    if (!v) tmp[n++] = '0';
    while (v && n < 23) {
        u32 d = (u32)(v % (u64)base);
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= (u64)base;
    }
    while (n > 0 && p < end) *p++ = tmp[--n];
    return p;
}

/* 两位补零（uptime 的百分秒） */
static char *append_2(char *p, char *end, u32 v)
{
    if (v > 99) v = 99;
    if (p < end) *p++ = (char)('0' + v / 10);
    if (p < end) *p++ = (char)('0' + v % 10);
    return p;
}

static void cpuid(u32 leaf, u32 sub, u32 *a, u32 *b, u32 *c, u32 *d)
{
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                     : "a"(leaf), "c"(sub));
}

static char *append_flag(char *p, char *end, const char *name, int on)
{
    if (!on) return p;
    p = append(p, end, " ");
    return append(p, end, name);
}

void proc_init(void)
{
    for (int i = 0; i < PROC_MAX; i++) {
        g_procs[i].used = 0;
        g_procs[i].fds = 0;
    }
    /* 0 号进程：内核 */
    proc_t *p = &g_procs[0];
    p->used = 1;
    p->pid = 0;
    p->ppid = 0;
    sset(p->name, "kernel", sizeof(p->name));
    p->state = PROC_RUNNING;
    p->fds = vfs_kernel_set();
    g_cur = p;
    g_next_pid = 1;
    serial_puts("[kernel] proc: kernel pid=0, /proc ready\n");
}

proc_t *proc_current(void) { return g_cur; }
void proc_set_current(proc_t *p) { g_cur = p; }

proc_t *proc_find(u32 pid)
{
    for (int i = 0; i < PROC_MAX; i++)
        if (g_procs[i].used && g_procs[i].pid == pid) return &g_procs[i];
    return 0;
}

proc_t *proc_at(int index)
{
    if (index < 0) return 0;
    int n = 0;
    for (int i = 0; i < PROC_MAX; i++) {
        if (!g_procs[i].used) continue;
        if (n == index) return &g_procs[i];
        n++;
    }
    return 0;
}

int proc_count(void)
{
    int n = 0;
    for (int i = 0; i < PROC_MAX; i++)
        if (g_procs[i].used) n++;
    return n;
}

static proc_t *proc_alloc(void)
{
    for (int i = 0; i < PROC_MAX; i++)
        if (!g_procs[i].used) return &g_procs[i];
    return 0;
}

int proc_spawn(const char *name)
{
    proc_t *p = proc_alloc();
    if (!p) return -1;
    for (u32 k = 0; k < sizeof(*p); k++) ((u8 *)p)[k] = 0;
    p->used = 1;
    p->pid = g_next_pid++;
    p->ppid = g_cur ? g_cur->pid : 0;
    sset(p->name, name, sizeof(p->name));
    p->state = PROC_READY;
    p->fds = (vfs_fdset_t *)kmalloc(sizeof(vfs_fdset_t));
    if (!p->fds) {
        p->used = 0;
        return -1;
    }
    /* 复制父进程 fd 表 */
    if (g_cur && g_cur->fds) {
        for (u32 i = 0; i < sizeof(vfs_fdset_t); i++)
            ((u8 *)p->fds)[i] = ((const u8 *)g_cur->fds)[i];
    } else {
        for (u32 i = 0; i < sizeof(vfs_fdset_t); i++) ((u8 *)p->fds)[i] = 0;
    }
    return (int)p->pid;
}

int proc_fork(void)
{
    proc_t *parent = g_cur;
    char nm[16];
    sset(nm, parent ? parent->name : "child", sizeof(nm));
    int pid = proc_spawn(nm);
    if (pid < 0) return -1;
    serial_puts("[kernel] proc: fork -> pid=");
    char b[16];
    itou((u64)pid, b, 10, 0);
    serial_puts(b);
    serial_puts("\n");
    return pid;
}

/* ---------------- /proc ---------------- */

u32 proc_format_ps(char *buf, u32 cap)
{
    char *p = buf, *end = buf + cap - 1;
    p = append(p, end, "PID  PPID STATE   NAME\n");
    for (int i = 0; i < PROC_MAX; i++) {
        proc_t *pr = &g_procs[i];
        if (!pr->used) continue;
        p = append_num(p, end, pr->pid, 10);
        p = append(p, end, "    ");
        p = append_num(p, end, pr->ppid, 10);
        p = append(p, end, "    ");
        const char *st = pr->state == PROC_RUNNING ? "RUN    " :
                         pr->state == PROC_READY ? "READY  " :
                         pr->state == PROC_EXITED ? "EXITED " : "FREE   ";
        p = append(p, end, st);
        p = append(p, end, pr->name);
        p = append(p, end, "\n");
    }
    *p = 0;
    return (u32)(p - buf);
}

/* 兼容 P10 的 /proc/tasks 与外壳 ps 命令 */
u32 proc_format_tasks(char *buf, u32 cap)
{
    return proc_format_ps(buf, cap);
}

u32 proc_format_cpuinfo(char *buf, u32 cap)
{
    char *p = buf, *end = buf + cap - 1;
    u32 a = 0, b = 0, c = 0, d = 0;
    char vendor[13];
    char brand[49];

    cpuid(0, 0, &a, &b, &c, &d);
    vendor[0] = (char)(b & 0xFF); vendor[1] = (char)((b >> 8) & 0xFF);
    vendor[2] = (char)((b >> 16) & 0xFF); vendor[3] = (char)((b >> 24) & 0xFF);
    vendor[4] = (char)(d & 0xFF); vendor[5] = (char)((d >> 8) & 0xFF);
    vendor[6] = (char)((d >> 16) & 0xFF); vendor[7] = (char)((d >> 24) & 0xFF);
    vendor[8] = (char)(c & 0xFF); vendor[9] = (char)((c >> 8) & 0xFF);
    vendor[10] = (char)((c >> 16) & 0xFF); vendor[11] = (char)((c >> 24) & 0xFF);
    vendor[12] = 0;

    u32 max_ext = 0;
    cpuid(0x80000000u, 0, &max_ext, &b, &c, &d);
    brand[0] = 0;
    if (max_ext >= 0x80000004u) {
        for (u32 leaf = 0x80000002u; leaf <= 0x80000004u; leaf++) {
            cpuid(leaf, 0, &a, &b, &c, &d);
            u32 regs[4] = { a, b, c, d };
            for (u32 i = 0; i < 4; i++) {
                for (u32 j = 0; j < 4; j++) {
                    u32 idx = (leaf - 0x80000002u) * 16u + i * 4u + j;
                    brand[idx] = (char)((regs[i] >> (j * 8)) & 0xFF);
                }
            }
        }
        brand[48] = 0;
    }
    char *bs = brand;
    while (*bs == ' ') bs++;
    int bl = 0;
    while (bs[bl]) bl++;
    while (bl > 0 && bs[bl - 1] == ' ') bl--;
    bs[bl] = 0;
    if (!*bs) bs = "unknown x86_64 CPU";

    cpuid(1, 0, &a, &b, &c, &d);
    u32 base_family = (a >> 8) & 0xF;
    u32 ext_family = (a >> 20) & 0xFF;
    u32 family = base_family;
    if (base_family == 0xF) family = base_family + ext_family;
    u32 base_model = (a >> 4) & 0xF;
    u32 ext_model = (a >> 16) & 0xF;
    u32 model = base_model | (ext_model << 4);
    u32 logical = (b >> 16) & 0xFF;
    if (!logical) logical = 1;

    p = append(p, end, "processor       : 0\nvendor_id       : ");
    p = append(p, end, vendor);
    p = append(p, end, "\ncpu family      : ");
    p = append_num(p, end, family, 10);
    p = append(p, end, "\nmodel           : ");
    p = append_num(p, end, model, 10);
    p = append(p, end, "\nmodel name      : ");
    p = append(p, end, bs);
    p = append(p, end, "\nstepping        : ");
    p = append_num(p, end, a & 0xF, 10);
    p = append(p, end, "\nlogical cpus    : ");
    p = append_num(p, end, logical, 10);
    p = append(p, end, "\nflags           :");
    p = append_flag(p, end, "fpu",   d & (1u << 0));
    p = append_flag(p, end, "tsc",   d & (1u << 4));
    p = append_flag(p, end, "msr",   d & (1u << 5));
    p = append_flag(p, end, "pae",   d & (1u << 6));
    p = append_flag(p, end, "apic",  d & (1u << 9));
    p = append_flag(p, end, "sep",   d & (1u << 11));
    p = append_flag(p, end, "pge",   d & (1u << 13));
    p = append_flag(p, end, "cmov",  d & (1u << 15));
    p = append_flag(p, end, "pat",   d & (1u << 16));
    p = append_flag(p, end, "mmx",   d & (1u << 23));
    p = append_flag(p, end, "fxsr",  d & (1u << 24));
    p = append_flag(p, end, "sse",   d & (1u << 25));
    p = append_flag(p, end, "sse2",  d & (1u << 26));
    p = append(p, end, "\n");
    if (max_ext >= 0x80000008u) {
        cpuid(0x80000008u, 0, &a, &b, &c, &d);
        p = append(p, end, "address sizes   : ");
        p = append_num(p, end, a & 0xFF, 10);
        p = append(p, end, " bits physical, ");
        p = append_num(p, end, (a >> 8) & 0xFF, 10);
        p = append(p, end, " bits virtual\n");
    }
    *p = 0;
    return (u32)(p - buf);
}

u32 proc_format_meminfo(char *buf, u32 cap)
{
    char *p = buf, *end = buf + cap - 1;
    u32 total_kb = mem_total_kb();
    u32 free_kb = mem_frames_free() * 4u;
    p = append(p, end, "MemTotal:       ");
    p = append_num(p, end, total_kb, 10);
    p = append(p, end, " kB\nMemFree:        ");
    p = append_num(p, end, free_kb, 10);
    p = append(p, end, " kB\nMemAvailable:   ");
    p = append_num(p, end, free_kb, 10);
    p = append(p, end, " kB\nframes_total ");
    p = append_num(p, end, mem_frames_total(), 10);
    p = append(p, end, "\nframes_free ");
    p = append_num(p, end, mem_frames_free(), 10);
    p = append(p, end, "\nheap_kb ");
    p = append_num(p, end, mem_heap_size() / 1024, 10);
    p = append(p, end, "\n");
    *p = 0;
    return (u32)(p - buf);
}

u32 proc_format_uptime(char *buf, u32 cap)
{
    char *p = buf, *end = buf + cap - 1;
    u32 ticks = pit_ticks();            /* PIT 100Hz（irq.c） */
    u32 sec = ticks / 100u;
    u32 cs = ticks % 100u;
    p = append_num(p, end, sec, 10);
    p = append(p, end, ".");
    p = append_2(p, end, cs);
    p = append(p, end, " 0.00\n");     /* 第二列：空闲累计（当前未统计，固定 0） */
    *p = 0;
    return (u32)(p - buf);
}

u32 proc_format_version(char *buf, u32 cap)
{
    char *p = buf, *end = buf + cap - 1;
    p = append(p, end, UMDOS_VERSION_LINE " (x86_64)\n");
    p = append(p, end, "kernel: 64-bit P19 procfs\n");
    p = append(p, end, "version: " UMDOS_VERSION "\n");
    *p = 0;
    return (u32)(p - buf);
}

u32 proc_format_mounts(char *buf, u32 cap)
{
    char *p = buf, *end = buf + cap - 1;
    p = append(p, end, "umdfs  /       v2 fs02\n");
    p = append(p, end, "proc   /proc   virtual\n");
    p = append(p, end, "devfs  /dev    virtual\n");
    *p = 0;
    return (u32)(p - buf);
}

/* ---------------- 自检 ---------------- */
int proc_selftest(void)
{
    int ok = 1;

    u32 before = (u32)proc_count();
    int cpid = proc_fork();
    int fork_ok = (cpid > 0) && (proc_count() == (int)before + 1);
    ok &= fork_ok;

    char buf[PROC_BUF];
    u32 n = proc_format_tasks(buf, sizeof(buf));
    int tasks_ok = (n > 0);
    /* 文本里必须能找到父进程和子进程的 pid */
    int found_child = 0;
    for (u32 i = 0; i + 1 < n; i++) {
        if (buf[i] == ' ' || !(buf[i] >= '0' && buf[i] <= '9')) continue;
        u32 v = 0;
        u32 j = i;
        while (j < n && buf[j] >= '0' && buf[j] <= '9') {
            v = v * 10 + (u32)(buf[j] - '0');
            j++;
        }
        if (v == (u32)cpid) found_child = 1;
    }
    ok &= (tasks_ok && found_child);

    /* fd 表克隆：子进程的 fd 0 也必须是打开状态 */
    proc_t *child = proc_find((u32)cpid);
    int fds_ok = (child && child->fds && child->fds->fd[0].used);   ok &= fds_ok;

    /* /proc 各文件都能生成内容 */
    u32 m = proc_format_meminfo(buf, sizeof(buf));
    u32 v = proc_format_version(buf, sizeof(buf));
    u32 mt = proc_format_mounts(buf, sizeof(buf));
    int gen_ok = (m > 0 && v > 0 && mt > 0);
    ok &= gen_ok;

    /* P19：五个核心文件都必须能生成非空内容 */
    u32 ci = proc_format_cpuinfo(buf, sizeof(buf));
    u32 up = proc_format_uptime(buf, sizeof(buf));
    u32 ps = proc_format_ps(buf, sizeof(buf));
    int p19_ok = (ci > 0 && up > 0 && ps > 0 && m > 0 && v > 0);
    ok &= p19_ok;

    serial_puts("[kernel] proc selftest: ");
    serial_puts(ok ? "fork/fd/tasks/proc ok" : "FAILED");
    serial_puts(" (fork_ok=");
    serial_putc((char)('0' + fork_ok));
    serial_puts(" tasks=");
    serial_putc((char)('0' + (tasks_ok && found_child)));
    serial_puts(" fds=");
    serial_putc((char)('0' + fds_ok));
    serial_puts(" proc=");
    serial_putc((char)('0' + gen_ok));
    serial_puts(")\n");
    serial_puts(p19_ok ? "[kernel] proc: procfs cpuinfo/meminfo/uptime/version/ps ok\n"
                       : "[kernel] proc: procfs FAILED\n");
    return ok ? 0 : -1;
}
