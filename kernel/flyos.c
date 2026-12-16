/**
 * @file flyos.c
 * @brief 静态周期任务与固定优先级抢占调度。
 */
#include "flyos.h"
#include "flyos_port.h"
#include <assert.h>
#include <string.h>

/*===========================================================================
 * 任务状态与内核存储
 *===========================================================================*/

typedef enum {
    TASK_WAITING, /* 等待下一次周期释放。 */
    TASK_READY    /* 本轮尚未完成，包括运行中与被抢占。 */
} task_state_t;

struct flyos_task {
    flyos_context_t     context;              /* 永久独立栈的保存现场。 */
    const char         *name;                 /* 借用至复位的任务名称。 */
    uintptr_t           stack_base;           /* 包含保护字的栈起点。 */
    size_t              stack_size;           /* 完整栈字节数。 */
    task_state_t        state;                /* 本轮是否可以运行。 */
    uint8_t             priority;             /* 0 最高，idle 最低且不可重复。 */
    uint64_t            period_us;            /* 固定周期，idle 为 0。 */
    uint64_t            phase_us;             /* 首轮相对启动基准的偏移。 */
    uint64_t            relative_deadline_us; /* 每轮相对计划释放的截止。 */
    uint64_t            next_release_us;      /* 最早尚未结算的计划释放点。 */
    bool                dispatched;           /* 本轮已经首次获得调度。 */
    bool                deadline_reported;    /* 本轮违约已经计数。 */
    flyos_task_timing_t timing;               /* 当前实例时间与累计诊断。 */
};

typedef struct {
    flyos_now_us_t now_us;     /* 初始化时冻结的单调时钟。 */
    uint64_t       epoch_us;   /* START SVC 建立的统一基准。 */
    uint64_t       sampled_us; /* 最近一次锁内采样，检测时钟倒退。 */
} kernel_clock_t;

static flyos_task_t   task_pool[FLYOS_MAX_TASKS] __attribute__((section(".bss.flyos_privileged")));
static size_t         task_count __attribute__((section(".bss.flyos_privileged")));
static flyos_task_t  *current_task __attribute__((section(".bss.flyos_privileged")));
static kernel_clock_t kernel_clock __attribute__((section(".bss.flyos_privileged")));
static bool           initialized __attribute__((section(".bss.flyos_privileged")));
static bool           started __attribute__((section(".bss.flyos_privileged")));

static_assert(FLYOS_MAX_TASKS == FLYOS_IDLE_PRIORITY + 1, "One slot per fixed priority");
static_assert(FLYOS_MIN_STACK_SIZE >= FLYOS_FRAME_MAX_BYTES + 16U, "Keep worst FPU frame space");

/*===========================================================================
 * 内部函数：时钟与计数
 *===========================================================================*/

/**
 * @brief 采样单调时钟，倒退时停止调度。
 * @return 当前绝对微秒。
 */
static uint64_t clock_read(void)
{
    uint64_t now = kernel_clock.now_us();
    if (now < kernel_clock.sampled_us) {
        flyos_port_protection_fault(FLYOS_FAULT_CLOCK);
    }
    kernel_clock.sampled_us = now;
    return now;
}

/**
 * @brief 计算绝对时刻并检查溢出。
 * @param[in] time 已确认的绝对微秒时刻。
 * @param[in] duration 待增加的微秒时长。
 * @return 无回绕的绝对微秒。
 */
static uint64_t time_add_checked(uint64_t time, uint64_t duration)
{
    if (duration > UINT64_MAX - time) {
        flyos_port_protection_fault(FLYOS_FAULT_CLOCK);
    }
    return time + duration;
}

/**
 * @brief 饱和累加诊断计数。
 * @param[in] value 原累计值。
 * @param[in] increment 本次新增数量。
 * @return 累加值，最大为 UINT32_MAX。
 */
static uint32_t counter_add_saturated(uint32_t value, uint64_t increment)
{
    return increment > UINT32_MAX - value ? UINT32_MAX : value + (uint32_t)increment;
}

/*===========================================================================
 * 内部函数：栈建立与完整性
 *===========================================================================*/

/**
 * @brief 检查任务栈首尾保护字。
 * @param[in] task 已确认属于静态池的任务。
 * @return true 为保护字完整。
 */
static bool task_stack_intact(const flyos_task_t *task)
{
    const uint32_t  bottom      = *(const volatile uint32_t *)task->stack_base;
    const uintptr_t top_address = task->stack_base + task->stack_size - sizeof(uint32_t);
    const uint32_t  top         = *(const volatile uint32_t *)top_address;
    return bottom == FLYOS_STACK_MAGIC_BOTTOM && top == FLYOS_STACK_MAGIC_TOP;
}

/**
 * @brief 检查任务句柄是否已在静态池中发布。
 * @param[in] task 待检查的句柄，仅比较地址。
 * @return true 为句柄已发布。
 */
static bool task_registered(const flyos_task_t *task)
{
    for (size_t index = 0U; index < task_count; ++index) {
        if (task == &task_pool[index]) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 填充栈并建立初始任务现场。
 * @param[out] task 尚未发布的任务槽。
 * @param[in] config 已校验的任务配置。
 * @return true 为初始现场建立成功。
 */
static bool task_prepare(flyos_task_t *task, const flyos_task_config_t *config)
{
    uintptr_t base = (uintptr_t)config->stack_buffer;
    memset(config->stack_buffer, FLYOS_STACK_FILL_BYTE, config->stack_size);
    uint32_t bottom = FLYOS_STACK_MAGIC_BOTTOM;
    uint32_t top    = FLYOS_STACK_MAGIC_TOP;
    memcpy((void *)base, &bottom, sizeof(bottom));
    memcpy((void *)(base + config->stack_size - sizeof(top)), &top, sizeof(top));
    uintptr_t saved_sp = flyos_port_init_stack(config->stack_buffer, config->stack_size, config->proc, config->param);
    if (saved_sp == 0U) {
        return false;
    }
    task->context.saved_sp     = saved_sp;
    task->context.stack_begin  = base + sizeof(uint32_t);
    task->context.stack_end    = base + config->stack_size - sizeof(uint32_t);
    task->context.guard_base   = (uintptr_t)config->guard_buffer;
    task->context.guard_size   = config->guard_size;
    task->name                 = config->name;
    task->stack_base           = base;
    task->stack_size           = config->stack_size;
    task->state                = config->priority == FLYOS_IDLE_PRIORITY ? TASK_READY : TASK_WAITING;
    task->priority             = config->priority;
    task->period_us            = (uint64_t)config->period_ticks * FLYOS_TICK_US;
    task->phase_us             = (uint64_t)config->phase_ticks * FLYOS_TICK_US;
    task->relative_deadline_us = (uint64_t)config->deadline_ticks * FLYOS_TICK_US;
    task->next_release_us      = 0U;
    task->dispatched           = false;
    task->deadline_reported    = false;
    memset(&task->timing, 0, sizeof(task->timing));
    return true;
}

/**
 * @brief 空闲任务处理函数。
 * @param[in] param 未使用的上下文。
 */
static void idle_proc(void *param)
{
    for (;;) {
        flyos_port_idle();
    }

    (void)param;
}

/*===========================================================================
 * 内部函数：周期释放与截止
 *===========================================================================*/

/**
 * @brief 记录本轮首次截止违约。
 * @param[in,out] task 当前可信用户任务，调用者已串行化状态。
 * @param[in] now 本次统一采样的绝对微秒。
 */
static void task_check_deadline(flyos_task_t *task, uint64_t now)
{
    if (task->state != TASK_READY || task->deadline_reported) {
        return;
    }
    if (now > task->timing.deadline_us) {
        task->timing.deadline_misses = counter_add_saturated(task->timing.deadline_misses, 1U);
        task->deadline_reported      = true;
    }
}

/**
 * @brief 接纳最近一轮或跳过重叠释放。
 * @param[in,out] task 周期非零的可信用户任务，调用者已串行化状态。
 * @param[in] now 本次统一采样的绝对微秒。
 * @note READY 保留旧实例；完成等待须在转 WAITING 前结算释放点。
 */
static void task_release_due(flyos_task_t *task, uint64_t now)
{
    if (now < task->next_release_us) {
        return;
    }
    uint64_t periods_elapsed = (now - task->next_release_us) / task->period_us;
    uint64_t release_us      = task->next_release_us + periods_elapsed * task->period_us;
    task->next_release_us    = time_add_checked(release_us, task->period_us);
    if (task->state == TASK_READY) {
        task->timing.missed_releases = counter_add_saturated(task->timing.missed_releases, periods_elapsed + 1U);
        return;
    }
    task->timing.missed_releases = counter_add_saturated(task->timing.missed_releases, periods_elapsed);
    task->timing.release_count   = counter_add_saturated(task->timing.release_count, 1U);
    task->timing.release_us      = release_us;
    task->timing.deadline_us     = time_add_checked(release_us, task->relative_deadline_us);
    task->dispatched             = false;
    task->deadline_reported      = false;
    task->state                  = TASK_READY;
}

/*===========================================================================
 * 公开接口：初始化与任务创建
 *===========================================================================*/

/**
 * @brief 冻结启动配置并建立 idle 任务。
 * @param[in] config 启动配置，允许位于 idle 栈内。
 * @return true 成功，false 为配置或状态错误。
 */
bool flyos_kernel_init(const flyos_kernel_config_t *config)
{
    bool thread_valid = flyos_port_thread_valid(true);
    if (!thread_valid || initialized) {
        return false;
    }
    if (config == NULL || config->now_us == NULL) {
        return false;
    }
    /* 描述允许暂存于 idle 栈中，必须在任何清栈操作之前按值保存。 */
    const flyos_kernel_config_t frozen_config = *config;
    config                                    = &frozen_config;

    bool stack_valid = flyos_port_stack_valid(config->idle_stack_buffer,
                                              config->idle_stack_size,
                                              config->idle_guard_buffer,
                                              config->idle_guard_size);
    if (!stack_valid) {
        return false;
    }
    bool configured = flyos_port_configure(config);
    if (!configured) {
        return false;
    }
    flyos_task_config_t idle = {.name         = "idle",
                                .proc         = idle_proc,
                                .param        = NULL,
                                .stack_buffer = config->idle_stack_buffer,
                                .stack_size   = config->idle_stack_size,
                                .priority     = FLYOS_IDLE_PRIORITY,
                                .guard_buffer = config->idle_guard_buffer,
                                .guard_size   = config->idle_guard_size};
    flyos_port_init();
    if (!task_prepare(&task_pool[0], &idle)) {
        return false;
    }
    task_count          = 1U;
    kernel_clock.now_us = config->now_us;
    initialized         = true;
    return true;
}

/**
 * @brief 校验并发布启动前的静态任务。
 * @param[in] config 任务配置；名称、栈及 param 有效至复位。
 * @return 成功返回不透明句柄，失败返回 NULL 且不发布任务槽。
 */
flyos_task_t *flyos_task_create(const flyos_task_config_t *config)
{
    bool thread_valid = flyos_port_thread_valid(false);
    if (!thread_valid || !initialized) {
        return NULL;
    }
    if (started || config == NULL) {
        return NULL;
    }
    /* 创建描述可位于待接管栈内；名称、param 等资源仍须独立永久有效。 */
    const flyos_task_config_t frozen_config = *config;
    config                                  = &frozen_config;
    if (config->name == NULL || config->proc == NULL) {
        return NULL;
    }
    if (config->priority >= FLYOS_IDLE_PRIORITY || task_count >= FLYOS_MAX_TASKS) {
        return NULL;
    }
    if (config->period_ticks == 0U || config->period_ticks > (flyos_tick_t)FLYOS_MAX_PERIOD_TICKS) {
        return NULL;
    }
    if (config->phase_ticks >= config->period_ticks) {
        return NULL;
    }
    if (config->deadline_ticks == 0U || config->deadline_ticks > config->period_ticks) {
        return NULL;
    }
    /* 端口统一检查栈/guard 几何、回绕及所有可信存储冲突。 */
    if (!flyos_port_stack_valid(config->stack_buffer, config->stack_size, config->guard_buffer, config->guard_size)) {
        return NULL;
    }
    for (size_t index = 0U; index < task_count; ++index) {
        if (config->priority == task_pool[index].priority) {
            return NULL;
        }
    }
    flyos_task_t *task = &task_pool[task_count];
    if (!task_prepare(task, config)) {
        return NULL;
    }
    ++task_count;
    return task;
}

/**
 * @brief 检查启动条件并进入 START SVC。
 * @return 条件不满足返回 false；真实端口成功后不返回。
 */
bool flyos_kernel_start(void)
{
    bool thread_valid = flyos_port_thread_valid(true);
    if (!thread_valid || !initialized) {
        return false;
    }
    if (started || task_count < 2U) {
        return false;
    }
    for (size_t index = 0U; index < task_count; ++index) {
        if (!task_stack_intact(&task_pool[index])) {
            return false;
        }
    }
    /* 用户任务尚未释放，借用 idle 现场校验启动；真正的首任务在 START SVC 内选择。 */
    uint32_t level = flyos_port_enter_critical();
    flyos_context_switch();
    flyos_port_exit_critical(level);
    if (!flyos_port_start_ready()) {
        return false;
    }
    flyos_port_start_scheduler();
    return true;
}

/*===========================================================================
 * 调度入口：建立周期、释放、选择与完成
 *===========================================================================*/

/**
 * @brief 建立统一基准并释放首轮任务。
 */
void flyos_context_start(void)
{
    if (!initialized || started) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    kernel_clock.epoch_us = clock_read();
    flyos_port_start_tick();
    for (size_t index = 1U; index < task_count; ++index) {
        flyos_task_t *task    = &task_pool[index];
        task->next_release_us = time_add_checked(kernel_clock.epoch_us, task->phase_us);
        task_release_due(task, kernel_clock.epoch_us);
    }
    started = true;
    flyos_context_switch();
}

/**
 * @brief 处理周期释放、截止诊断和抢占请求。
 */
void flyos_systick_handler(void)
{
    bool isr_valid = flyos_port_isr_valid();
    if (!isr_valid || !started) {
        flyos_port_fault();
    }
    uint32_t level = flyos_port_enter_critical();
    flyos_port_domains_check();
    uint64_t now          = clock_read();
    bool     higher_ready = false;
    for (size_t index = 1U; index < task_count; ++index) {
        flyos_task_t *task = &task_pool[index];
        /* 先检查旧实例，再检查可能已经迟到的新释放实例。 */
        task_check_deadline(task, now);
        task_release_due(task, now);
        task_check_deadline(task, now);
        if (task->state != TASK_READY || current_task == NULL) {
            continue;
        }
        if (task->priority < current_task->priority) {
            higher_ready = true;
        }
    }
    /* 完成接口解锁后可能被本 tick 打断；当前任务也可能刚在循环中重新释放。 */
    bool reschedule = false;
    if (current_task != NULL) {
        reschedule = current_task->state != TASK_READY || higher_ready;
    }
    flyos_port_exit_critical(level);
    if (reschedule) {
        flyos_port_yield();
    }
}

/**
 * @brief 选择最高优先级 READY 任务。
 */
void flyos_context_switch(void)
{
    flyos_task_t *next = NULL;
    for (size_t index = 0U; index < task_count; ++index) {
        flyos_task_t *task = &task_pool[index];
        if (task->state != TASK_READY) {
            continue;
        }
        if (next == NULL || task->priority < next->priority) {
            next = task;
        }
    }
    if (next == NULL || !task_stack_intact(next)) {
        flyos_port_fault();
    }
    /* 诊断附随实际选择；恢复被抢占任务不重记首次启动延迟。 */
    if (started && next->priority != FLYOS_IDLE_PRIORITY) {
        uint64_t now = clock_read();
        task_check_deadline(next, now);
        if (!next->dispatched) {
            uint64_t start_delay_us = now - next->timing.release_us;
            if (start_delay_us > next->timing.max_start_delay_us) {
                next->timing.max_start_delay_us = start_delay_us;
            }
            next->dispatched = true;
        }
    }
    current_task = next;
}

/**
 * @brief 提交完成并等待严格更晚的释放。
 * @return OK 为合法完成；STATE 为调用上下文不允许，统计保持不变。
 */
flyos_status_t flyos_task_wait_period(void)
{
    bool thread_valid = flyos_port_thread_valid(true);
    if (!thread_valid || !started) {
        return FLYOS_STATE;
    }
    if (current_task == NULL) {
        return FLYOS_STATE;
    }
    if (current_task->priority == FLYOS_IDLE_PRIORITY || current_task->state != TASK_READY) {
        return FLYOS_STATE;
    }
    bool domain_active = flyos_port_domain_active(current_task);
    if (domain_active) {
        return FLYOS_STATE;
    }
    uint32_t      level = flyos_port_enter_critical();
    flyos_task_t *task  = current_task;
    uint64_t      now   = clock_read();
    task_check_deadline(task, now);
    task->timing.completion_count = counter_add_saturated(task->timing.completion_count, 1U);
    task_release_due(task, now);
    task->state = TASK_WAITING;
    flyos_port_exit_critical(level);
    flyos_port_yield();
    return FLYOS_OK;
}

/*===========================================================================
 * 公开接口：当前身份与诊断
 *===========================================================================*/

/**
 * @brief 读取当前运行任务身份。
 * @return 启动后返回当前不透明句柄，启动前返回 NULL。
 */
flyos_task_t *flyos_task_current(void)
{
    uint32_t      level = flyos_port_enter_critical();
    flyos_task_t *task  = started ? current_task : NULL;
    flyos_port_exit_critical(level);
    return task;
}

/**
 * @brief 按单调时钟计算经过的 tick。
 * @return 启动后模 2^32 的 tick 数，启动前为 0。
 */
flyos_tick_t flyos_kernel_get_ticks(void)
{
    uint32_t     level = flyos_port_enter_critical();
    flyos_tick_t ticks = 0U;
    if (started) {
        uint64_t now = clock_read();
        ticks        = (flyos_tick_t)((now - kernel_clock.epoch_us) / FLYOS_TICK_US);
    }
    flyos_port_exit_critical(level);
    return ticks;
}

/**
 * @brief 读取最近已发布的周期实例快照。
 * @param[in] task 已创建的任务句柄。
 * @param[out] out 非空输出，失败时保持原值。
 * @return true 取得副本；false 为首轮未发布或参数、调用上下文无效。
 */
bool flyos_task_get_period(const flyos_task_t *task, flyos_task_period_t *out)
{
    if (out == NULL || !flyos_port_thread_valid(false) || !started) {
        return false;
    }
    uint32_t level = flyos_port_enter_critical();
    /* 释放计数饱和而不回绕，零同时排除 idle 与尚未发布首轮的任务。 */
    bool published = task_registered(task) && task->timing.release_count != 0U;
    if (published) {
        out->release_us      = task->timing.release_us;
        out->next_release_us = task->next_release_us;
        out->active          = task->state == TASK_READY;
    }
    flyos_port_exit_critical(level);
    return published;
}

/**
 * @brief 任务执行时间统计查询。
 *
 * @param[in] task 已创建的非空闲周期任务句柄。
 * @param[out] out 非空统计副本，失败保持原值。
 * @return 启动后特权线程读取成功返回 true，参数、阶段或调用上下文无效返回 false。
 */
bool flyos_task_get_timing(const flyos_task_t *task, flyos_task_timing_t *out)
{
    if (out == NULL) {
        return false;
    }
    bool thread_valid = flyos_port_thread_valid(false);
    if (!thread_valid || !started) {
        return false;
    }
    uint32_t level = flyos_port_enter_critical();
    bool     valid = task_registered(task) && task->priority != FLYOS_IDLE_PRIORITY;
    if (valid) {
        *out = task->timing;
    }
    flyos_port_exit_critical(level);
    return valid;
}

/**
 * @brief 复制任务诊断并估算栈水位。
 * @param[in] task 已创建的任务句柄。
 * @param[out] out 非空输出，失败时保持原值。
 * @return true 取得副本；false 为参数、身份或调用上下文拒绝。
 */
bool flyos_task_get_info(const flyos_task_t *task, flyos_task_info_t *out)
{
    if (out == NULL) {
        return false;
    }
    bool thread_valid = flyos_port_thread_valid(false);
    if (!thread_valid || !initialized) {
        return false;
    }
    uint32_t level = flyos_port_enter_critical();
    if (!task_registered(task)) {
        flyos_port_exit_critical(level);
        return false;
    }
    flyos_task_info_t snapshot = {.name          = task->name,
                                  .stack_begin   = task->stack_base,
                                  .stack_size    = task->stack_size,
                                  .saved_sp      = task->context.saved_sp,
                                  .priority      = task->priority,
                                  .ready         = task->state == TASK_READY,
                                  .domain_active = flyos_port_domain_active(task),
                                  .guard_intact  = task_stack_intact(task),
                                  .timing        = task->timing};
    flyos_port_exit_critical(level);
    /* 锁外按填充值估算栈使用量。 */
    size_t                  unused = sizeof(uint32_t);
    const volatile uint8_t *bytes  = (const volatile uint8_t *)snapshot.stack_begin;
    while (unused < snapshot.stack_size - sizeof(uint32_t) && bytes[unused] == FLYOS_STACK_FILL_BYTE) {
        ++unused;
    }
    snapshot.stack_high_water_bytes = snapshot.stack_size - unused;
    *out                            = snapshot;
    return true;
}

/*===========================================================================
 * 端口契约：可信现场与存储边界
 *===========================================================================*/

/**
 * @brief 向端口借出可信父现场。
 * @return 尚未选择任务返回 NULL，栈损坏进入 FRAME 故障。
 */
flyos_context_t *flyos_context_current(void)
{
    if (current_task == NULL) {
        return NULL;
    }
    if (!task_stack_intact(current_task)) {
        flyos_port_fault();
    }
    return &current_task->context;
}

/**
 * @brief 向端口借出当前可信 owner。
 * @return 启动后返回当前任务，启动前返回 NULL。
 */
flyos_task_t *flyos_context_owner(void)
{
    return started ? current_task : NULL;
}

/**
 * @brief 检查候选与任务栈、guard 及内核元数据是否相交。
 * @param[in] begin 候选半开区间起点。
 * @param[in] end 候选半开区间终点。
 * @return true 为相交或无效范围。
 */
bool flyos_task_storage_overlaps(uintptr_t begin, uintptr_t end)
{
    if (begin >= end) {
        return true;
    }
    for (size_t index = 0U; index < task_count; ++index) {
        const flyos_task_t *task = &task_pool[index];
        uintptr_t           low  = task->stack_base - task->context.guard_size;
        if (begin < task->stack_base + task->stack_size && low < end) {
            return true;
        }
    }
    const flyos_memory_range_t metadata[] = {{(uintptr_t)task_pool, (uintptr_t)(task_pool + FLYOS_MAX_TASKS)},
                                             {(uintptr_t)&task_count, (uintptr_t)(&task_count + 1)},
                                             {(uintptr_t)&current_task, (uintptr_t)(&current_task + 1)},
                                             {(uintptr_t)&kernel_clock, (uintptr_t)(&kernel_clock + 1)},
                                             {(uintptr_t)&initialized, (uintptr_t)(&initialized + 1)},
                                             {(uintptr_t)&started, (uintptr_t)(&started + 1)}};
    for (size_t index = 0U; index < sizeof(metadata) / sizeof(metadata[0]); ++index) {
        if (begin < metadata[index].end && metadata[index].begin < end) {
            return true;
        }
    }
    return false;
}
