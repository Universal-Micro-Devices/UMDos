/* task.c - 内核线程与轮转调度（P5；P15 起每 CPU 独立就绪队列）
 *
 * 设计要点：
 *   - tasks[] 是全局线程表，task_t.cpu 决定线程属于哪个 CPU 的就绪队列；
 *   - cur[MAX_CPUS] 是每 CPU 的“当前线程”，cpu 0 = BSP，其余 = AP；
 *   - next_ready() 只在本 CPU 的队列里挑，BSP/AP 互不迁移线程；
 *   - 线程表只在 BSP 侧创建/注销时加锁，上下文切换本身不加锁
 *     （切换时持有锁会让另一个 CPU 永久等锁）。
 */
#include "task.h"
#include "io.h"
#include "mem.h"
#include "gdt.h"
#include "idt.h"
#include "percpu.h"
#include "spinlock.h"

extern void switch_ctx(u64 *old_rsp, u64 new_rsp);

static task_t tasks[TASK_MAX];
static int cur[MAX_CPUS];
static volatile u32 switch_count;
static u32 tick_count;
static spinlock_t task_lock;

/* 当前 CPU 的线程槽位；调度器尚未初始化时返回 -1 */
static int cur_slot(void)
{
    u32 c = cpu_index();
    if (c >= MAX_CPUS) c = 0;
    return cur[c];
}

task_t *task_current(void)
{
    int s = cur_slot();
    return s >= 0 ? &tasks[s] : 0;
}

u32 sched_switches(void) { return switch_count; }

u32 sched_tasks(void)
{
    u32 n = 0;
    for (int i = 0; i < TASK_MAX; i++)
        if (tasks[i].state != TASK_FREE) n++;
    return n;
}

static void task_build_stack(task_t *t, void (*entry)(void))
{
    u64 *sp = (u64 *)(t->kstack_top);
    *--sp = (u64)(u64)entry;      /* switch_ctx 最后 ret 到这里 */
    *--sp = 0;                    /* rbx */
    *--sp = 0;                    /* rbp */
    *--sp = 0;                    /* r12 */
    *--sp = 0;                    /* r13 */
    *--sp = 0;                    /* r14 */
    *--sp = 0;                    /* r15 */
    t->rsp = (u64)(u64)sp;
}

/* 调用者必须持有 task_lock */
static int alloc_slot(void)
{
    for (int i = 1; i < TASK_MAX; i++)
        if (tasks[i].state == TASK_FREE) return i;
    return -1;
}

int task_create_on(u32 cpu, const char *name, void (*entry)(void))
{
    if (cpu >= MAX_CPUS || !entry) return -1;

    u64 f = irq_save();
    spin_lock(&task_lock);
    int slot = alloc_slot();
    if (slot < 0) {
        spin_unlock(&task_lock);
        irq_restore(f);
        return -1;
    }
    task_t *t = &tasks[slot];
    for (u32 k = 0; k < sizeof(*t); k++) ((u8 *)t)[k] = 0;
    t->id = (u32)slot;
    t->cpu = cpu;
    t->state = TASK_READY;
    t->is_user = 0;
    strcpy_s(t->name, sizeof(t->name), name);

    u8 *stk = (u8 *)kmalloc(TASK_STACK);
    if (!stk) {
        t->state = TASK_FREE;
        spin_unlock(&task_lock);
        irq_restore(f);
        return -1;
    }
    t->kstack_top = (u64)(u64)(stk + TASK_STACK);
    task_build_stack(t, entry);
    spin_unlock(&task_lock);
    irq_restore(f);

    {
        char line[64], *p = line;
        p = kputs(p, "[kernel] task created: ");
        p = kputs(p, name);
        if (cpu) {
            p = kputs(p, " (cpu=");
            p = itou((u64)cpu, p, 10, 0);
            p = kputs(p, ")");
        }
        p = kputs(p, "\n");
        serial_puts(line);
    }
    return slot;
}

int task_create(const char *name, void (*entry)(void))
{
    return task_create_on(0, name, entry);
}

int sched_register_cpu(u32 cpu, const char *name, u64 kstack_top)
{
    if (cpu == 0 || cpu >= MAX_CPUS || !kstack_top) return -1;

    u64 f = irq_save();
    spin_lock(&task_lock);
    int slot = alloc_slot();
    if (slot < 0) {
        spin_unlock(&task_lock);
        irq_restore(f);
        return -1;
    }
    task_t *t = &tasks[slot];
    for (u32 k = 0; k < sizeof(*t); k++) ((u8 *)t)[k] = 0;
    t->id = (u32)slot;
    t->cpu = cpu;
    t->state = TASK_RUNNING;      /* 就是即将在 AP 上跑起来的那条执行流 */
    t->rsp = 0;                   /* 首次 switch_ctx 会写入真实 rsp */
    t->kstack_top = kstack_top;
    strcpy_s(t->name, sizeof(t->name), name);
    cur[cpu] = slot;
    spin_unlock(&task_lock);
    irq_restore(f);

    {
        char line[64], *p = line;
        p = kputs(p, "[kernel] sched: cpu");
        p = itou((u64)cpu, p, 10, 0);
        p = kputs(p, " main task registered\n");
        serial_puts(line);
    }
    return slot;
}

void sched_cpu_failed(u32 cpu)
{
    u64 f = irq_save();
    spin_lock(&task_lock);
    for (int i = 0; i < TASK_MAX; i++)
        if (tasks[i].cpu == cpu && tasks[i].state != TASK_FREE)
            tasks[i].state = TASK_DEAD;
    if (cpu < MAX_CPUS) cur[cpu] = -1;
    spin_unlock(&task_lock);
    irq_restore(f);
}

void sched_init(void)
{
    for (int i = 0; i < TASK_MAX; i++) {
        tasks[i].state = TASK_FREE;
        tasks[i].id = (u32)i;
        tasks[i].cpu = 0;
        tasks[i].exit_code = 0;
        tasks[i].switches = 0;
        tasks[i].name[0] = 0;
        tasks[i].rsp = 0;
        tasks[i].kstack_top = 0;
        tasks[i].is_user = 0;
    }
    for (int i = 0; i < MAX_CPUS; i++) cur[i] = -1;
    spin_init(&task_lock);

    /* 0 号是 BSP 当前主线程（就是现在这条执行流） */
    cur[0] = 0;
    tasks[0].state = TASK_RUNNING;
    tasks[0].cpu = 0;
    tasks[0].kstack_top = 0x90000;
    tasks[0].rsp = 0;
    strcpy_s(tasks[0].name, sizeof(tasks[0].name), "main");
    tss_set_rsp0(tasks[0].kstack_top);
    serial_puts("[kernel] sched: main task registered\n");
}

static int next_ready(u32 cpu, int from)
{
    for (int k = 1; k <= TASK_MAX; k++) {
        int i = (from + k) % TASK_MAX;
        if (i == from) continue;
        if (tasks[i].state == TASK_READY && tasks[i].cpu == cpu) return i;
    }
    return -1;
}

void sched_yield(void)
{
    u32 cpu = cpu_index();
    if (cpu >= MAX_CPUS) return;

    u64 flags = irq_save();
    int prev = cur[cpu];
    if (prev < 0) {
        irq_restore(flags);
        return;
    }

    int next = next_ready(cpu, prev);
    if (next >= 0) {
        char line[72], *p = line;      /* 整行一次输出：多核不插字符 */
        p = kputs(p, "[sched] ");
        if (cpu) {
            p = kputs(p, "cpu");
            p = itou((u64)cpu, p, 10, 0);
            p = kputs(p, ": ");
        }
        p = kputs(p, tasks[prev].name);
        p = kputs(p, " -> ");
        p = kputs(p, tasks[next].name);
        p = kputs(p, "\n");
        serial_puts(line);

        if (tasks[prev].state == TASK_RUNNING) tasks[prev].state = TASK_READY;
        tasks[next].state = TASK_RUNNING;
        tasks[prev].switches++;
        cur[cpu] = next;
        __sync_fetch_and_add(&switch_count, 1);
        if (cpu == 0) tss_set_rsp0(tasks[next].kstack_top);   /* TSS 全局，只有 BSP 用 */
        switch_ctx(&tasks[prev].rsp, tasks[next].rsp);
    }
    irq_restore(flags);
}

void sched_tick(void)
{
    tick_count++;
    if ((tick_count % TASK_QUANTUM) == 0)
        sched_yield();
}

/* 本 CPU 是否还有 READY 线程（调度器读 state 不加锁，见文件头说明） */
static int cpu_has_ready(u32 cpu)
{
    for (int i = 0; i < TASK_MAX; i++)
        if (tasks[i].state == TASK_READY && tasks[i].cpu == cpu) return 1;
    return 0;
}

void sched_ap_main(u32 cpu)
{
    for (;;) {
        sched_yield();
        /* yield 返回只代表“这一轮没有别的线程可切”，必须再试一次：
         * 从别的线程切回来时，就绪队列里可能还有刚被抢占的线程。
         * 只有本 CPU 的线程全部结束才停机（AP 中断关闭、没有 LAPIC
         * 定时器，本内核也不会再往停机的 CPU 投递新线程）。 */
        if (!cpu_has_ready(cpu)) hlt();
    }
}

void task_exit(int code)
{
    task_t *t = task_current();
    if (t) {
        char line[64], *p = line;
        t->exit_code = code;
        t->state = TASK_DEAD;
        p = kputs(p, "[kernel] task exit: ");
        p = kputs(p, t->name);
        if (t->cpu) {
            p = kputs(p, " (cpu=");
            p = itou((u64)t->cpu, p, 10, 0);
            p = kputs(p, ")");
        }
        p = kputs(p, "\n");
        serial_puts(line);
    }
    for (;;) {
        sched_yield();
        /* 没有可运行任务时也绝不能再回到死任务 */
        __asm__ volatile("hlt");
    }
}
