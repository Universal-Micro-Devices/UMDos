/* task.h - 内核线程、轮转调度与用户进程（P5）
 *
 * P15+：每个 CPU 有独立就绪队列（task_t.cpu 是所属 CPU），
 * BSP 不会把 AP 的线程迁到自己的队列，AP 也不会跑到 BSP 的线程上。
 */
#ifndef TASK_H
#define TASK_H

#include "types.h"

#define TASK_MAX      16
#define TASK_STACK    8192
#define TASK_QUANTUM  5          /* tick 数 */

enum { TASK_FREE = 0, TASK_READY, TASK_RUNNING, TASK_DEAD };

typedef struct {
    u64 rsp;                     /* 保存的内核栈指针 */
    u64 kstack_top;              /* 内核栈顶（TSS.rsp0 用） */
    u32 id;
    u32 cpu;                     /* 所属 CPU 槽位（每 CPU 就绪队列） */
    char name[12];
    int state;
    u64 switches;
    int exit_code;
    int is_user;
} task_t;

void  sched_init(void);
void  sched_yield(void);
void  sched_tick(void);          /* IRQ0 调用 */
task_t *task_current(void);
int   task_create(const char *name, void (*entry)(void));            /* BSP 队列 */
int   task_create_on(u32 cpu, const char *name, void (*entry)(void)); /* 指定 CPU 队列 */
void  task_exit(int code) __attribute__((noreturn));
u32   sched_switches(void);
u32   sched_tasks(void);

/* 每 CPU 调度（AP 启动用）：BSP 先在目标 CPU 的队列上登记“主线程”，
 * AP 一进来就用自己的栈跑自己的队列，绝不碰 BSP 的 current。 */
int   sched_register_cpu(u32 cpu, const char *name, u64 kstack_top);
void  sched_ap_main(u32 cpu) __attribute__((noreturn));
void  sched_cpu_failed(u32 cpu);   /* AP 没起来：注销该 CPU 的线程，避免幽灵任务 */

/* 用户态（P6） */
int   user_run(const void *elf, u32 len, u32 *entry_rip, u32 *user_rsp);

#endif
