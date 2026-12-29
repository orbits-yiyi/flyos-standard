/**
 * @file flyos.c
 * @brief 单核静态周期调度。
 *
 * 启动前按创建顺序分配任务，运行时按优先级选择就绪位。
 * 节拍批量发布就绪位，首次派发、诊断或扫描时才补记实例时间。
 * 被抢占的任务仍持有当前实例，完成时须先结算重叠释放再转入等待。
 */
#include "flyos.h"
#include "flyos_port.h"
#include "flyos_safety.h"

#include <assert.h>
#include <string.h>

/* ================================================================================= */
/* 调度常量与编译期约束 */
/* ================================================================================= */

/* idle 占用任务池首项，优先级 0 留给最高优先级的用户任务。 */
#define IDLE_TASK_INDEX  0U
#define FIRST_USER_INDEX (IDLE_TASK_INDEX + 1U)

/* 公共周期超过表容量时按绝对时间扫描。每个优先级占一位。 */
#define RELEASE_TABLE_TICKS 32U

static_assert(FLYOS_MAX_TASKS <= 8U, "One release set must fit in a byte");

static_assert(FLYOS_MAX_TASKS == FLYOS_IDLE_PRIORITY + 1, "One slot per fixed priority");
static_assert(FLYOS_MIN_STACK_SIZE >= FLYOS_FRAME_MAX_BYTES + 16U, "Keep worst FPU frame space");

/* ================================================================================= */
/* 任务、释放表与时钟类型 */
/* ================================================================================= */

/* 从释放到提交完成算作一个实例，抢占期间仍处于就绪态。 */
typedef enum {
    TASK_WAITING, /* 等待下一次周期释放。 */
    TASK_READY    /* 本轮尚未完成，包括运行中与被抢占。 */
} task_state_t;

/* 任务控制块由静态池持有。端口依赖 context 位于首地址。 */
struct flyos_task {
    _Alignas(16) flyos_context_t context; /* 端口保存和恢复的可信现场。 */

    const char *name;       /* 创建方提供，借用至复位。 */
    uintptr_t   stack_base; /* 含两端保护字的栈起点。 */
    size_t      stack_size; /* 完整栈容量，单位为字节。 */

    task_state_t state;    /* 本轮等待或已经登记就绪。 */
    uint8_t      priority; /* 静态优先级，0 最高。 */

    uint64_t period_us;            /* 固定周期，idle 为零。 */
    uint64_t phase_us;             /* 首轮相对启动时刻的偏移。 */
    uint64_t relative_deadline_us; /* 相对计划释放的软截止。 */
    uint64_t next_release_us;      /* 最早尚未结算的计划点。 */

    bool     dispatched;        /* 本轮是否已经首次派发。 */
    bool     deadline_reported; /* 本轮是否已经记录截止违约。 */
    uint32_t ready_bit;         /* 创建时按优先级生成的位。 */

    flyos_task_timing_t timing; /* 本轮时间与跨轮累计诊断。 */
};

/* 释放表的一拍，两个位图均按静态优先级索引。 */
typedef struct {
    uint8_t due_mask;      /* 到期任务，位号即优先级。 */
    uint8_t deadline_mask; /* 本拍需检查相对截止的活动任务。 */
} release_row_t;

/* cursor 指向下一拍。length 为零时按任务的绝对计划点扫描。 */
typedef struct {
    uint64_t next_tick_us;  /* 下一格的绝对计划点。 */
    uint32_t prepared_mask; /* 已核对下次计划的等待任务。 */
    uint32_t deferred_mask; /* 已就绪，尚未填写实例时间的任务。 */

    uint8_t       length;                    /* 表中一个完整周期的拍数。 */
    uint8_t       cursor;                    /* 下一格下标。 */
    release_row_t rows[RELEASE_TABLE_TICKS]; /* 静态周期表。 */
} release_table_t;

/* 周期调度与受限域共享同一条单调时间线。 */
typedef struct {
    flyos_now_us_t now_us;     /* 初始化时冻结的单调时钟。 */
    uint64_t       epoch_us;   /* START SVC 建立的统一基准。 */
    uint64_t       sampled_us; /* 调度和域期限共用的最近一次有效采样。 */
} kernel_clock_t;

/* ================================================================================= */
/* 调度器状态 */
/* ================================================================================= */

/* 任务池按创建顺序登记。调度时从 ready_mask 取优先级，再查对应的池下标。 */
static FLYOS_PRIVILEGED_DATA flyos_task_t    task_pool[FLYOS_MAX_TASKS];
static FLYOS_PRIVILEGED_DATA release_table_t releases;
static FLYOS_PRIVILEGED_DATA uint8_t         task_index_by_priority[FLYOS_MAX_TASKS];
static FLYOS_PRIVILEGED_DATA uint32_t        ready_mask;
static FLYOS_PRIVILEGED_DATA size_t          task_count;
static FLYOS_PRIVILEGED_DATA flyos_task_t   *current_task;

/* 初始化成功后冻结时钟源，START SVC 建立周期基准后才允许查询节拍。 */
static FLYOS_PRIVILEGED_DATA kernel_clock_t kernel_clock;
static FLYOS_PRIVILEGED_DATA bool           initialized;
static FLYOS_PRIVILEGED_DATA bool           started;

/* ================================================================================= */
/* 调度算法与时间计算 */
/* ================================================================================= */

/**
 * @brief 计算绝对时刻并检查溢出。
 *
 * @param[in] time_us 已确认的绝对微秒时刻。
 * @param[in] duration_us 待增加的微秒时长。
 * @return 无回绕的绝对微秒。
 */
static uint64_t time_add_checked(uint64_t time_us, uint64_t duration_us)
{
    if (duration_us > UINT64_MAX - time_us) {
        flyos_port_protection_fault(FLYOS_FAULT_CLOCK);
    }
    return time_us + duration_us;
}

/**
 * @brief 饱和累加诊断计数。
 *
 * @param[in] value 原累计值。
 * @param[in] increment 本次新增数量。
 * @return 累加值，最大为 UINT32_MAX。
 */
static uint32_t counter_add_saturated(uint32_t value, uint64_t increment)
{
    return increment > UINT32_MAX - value ? UINT32_MAX : value + (uint32_t)increment;
}

/* --------------------------------------------------------------------------------- */
/* 任务登记与栈管理 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 检查任务栈首尾保护字。
 *
 * @param[in] task 已确认属于静态池的任务。
 * @return true 为保护字完整。
 */
static bool task_stack_intact(const flyos_task_t *task)
{
    const uint32_t  bottom      = *(const uint32_t volatile *)task->stack_base;
    const uintptr_t top_address = task->stack_base + task->stack_size - sizeof(uint32_t);
    const uint32_t  top         = *(const uint32_t volatile *)top_address;
    return bottom == FLYOS_STACK_MAGIC_BOTTOM && top == FLYOS_STACK_MAGIC_TOP;
}

/**
 * @brief 检查任务句柄是否已在静态池中发布。
 *
 * @param[in] task 待检查的句柄，仅比较地址。
 * @return true 为句柄已发布。
 */
static bool task_registered(const flyos_task_t *task)
{
    for (size_t task_index = 0U; task_index < task_count; ++task_index) {
        if (task == &task_pool[task_index]) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 填充栈并建立初始任务现场。
 *
 * @param[out] task 尚未发布的任务槽。
 * @param[in] config 已校验的任务配置。
 * @return true 为初始现场建立成功。
 */
static bool task_prepare(flyos_task_t *task, const flyos_task_config_t *config)
{
    const uintptr_t base   = (uintptr_t)config->stack_buffer;
    const uint32_t  bottom = FLYOS_STACK_MAGIC_BOTTOM;
    const uint32_t  top    = FLYOS_STACK_MAGIC_TOP;

    memset(config->stack_buffer, FLYOS_STACK_FILL_BYTE, config->stack_size);
    memcpy(config->stack_buffer, &bottom, sizeof(bottom));
    memcpy((void *)(base + config->stack_size - sizeof(top)), &top, sizeof(top));

    uintptr_t saved_sp = flyos_port_init_stack(config->stack_buffer, config->stack_size,
                                               config->proc, config->param);
    if (saved_sp == 0U) {
        return false;
    }

    /* 端口只使用两端保护字之间的空间，诊断保留完整栈范围。 */
    task->context.saved_sp    = saved_sp;
    task->context.stack_begin = base + sizeof(bottom);
    task->context.stack_end   = base + config->stack_size - sizeof(top);
    task->context.guard_base  = (uintptr_t)config->guard_buffer;
    task->context.guard_size  = config->guard_size;
    task->context.domain      = NULL;

    task->name                 = config->name;
    task->stack_base           = base;
    task->stack_size           = config->stack_size;
    task->priority             = config->priority;
    task->ready_bit            = UINT32_C(1) << config->priority;
    task->period_us            = (uint64_t)config->period_ticks * FLYOS_TICK_US;
    task->phase_us             = (uint64_t)config->phase_ticks * FLYOS_TICK_US;
    task->relative_deadline_us = (uint64_t)config->deadline_ticks * FLYOS_TICK_US;

    task->state             = config->priority == FLYOS_IDLE_PRIORITY ? TASK_READY : TASK_WAITING;
    task->next_release_us   = 0U;
    task->dispatched        = false;
    task->deadline_reported = false;
    memset(&task->timing, 0, sizeof(task->timing));
    return true;
}

/**
 * @brief 空闲任务处理函数。
 *
 * @param[in] param 未使用的上下文。
 */
static void idle_proc(void *param)
{
    (void)param;
    for (;;) {
        flyos_port_idle();
    }
}

/**
 * @brief 在调度锁外按填充值估算栈水位，不读取两端的保护字。
 *
 * @param[in] snapshot 已验证任务的非空快照，快照和任务栈在扫描期间有效。
 * @return 从栈顶到未改写区末端的估算字节数，扫描期间任务仍可能运行。
 */
static size_t stack_high_water_bytes(const flyos_task_info_t *snapshot)
{
    size_t                  unused_bytes = sizeof(uint32_t);
    const uint8_t volatile *bytes        = (const uint8_t volatile *)snapshot->stack_begin;
    while (unused_bytes < snapshot->stack_size - sizeof(uint32_t) &&
           bytes[unused_bytes] == FLYOS_STACK_FILL_BYTE) {
        ++ unused_bytes;
    }
    return snapshot->stack_size - unused_bytes;
}

/* --------------------------------------------------------------------------------- */
/* 实例释放与截止检查 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 记录本轮首次截止违约。
 *
 * @param[in,out] task 当前可信用户任务，调用者已串行化状态。
 * @param[in] now_us 本次统一采样的绝对微秒。
 */
static void task_check_deadline(flyos_task_t *task, uint64_t now_us)
{
    if (task->state != TASK_READY || task->deadline_reported) {
        return;
    }
    if (now_us > task->timing.deadline_us) {
        task->timing.deadline_misses = counter_add_saturated(task->timing.deadline_misses, 1U);
        task->deadline_reported      = true;
    }
}

/**
 * @brief 登记本轮计划时间，清除上轮派发和违约标记。
 *
 * @param[in,out] task 已通过释放检查的周期任务。
 * @param[in] release_us 本轮计划点，单位为微秒。下一计划点已经过溢出检查。
 */
static inline void record_release(flyos_task_t *task, uint64_t release_us)
{
    task->timing.release_us    = release_us;
    task->timing.deadline_us   = release_us + task->relative_deadline_us;
    task->timing.release_count = counter_add_saturated(task->timing.release_count, 1U);
    task->dispatched           = false;
    task->deadline_reported    = false;
    task->state                = TASK_READY;
}

/**
 * @brief 补记一次已由节拍置位的释放，推进任务的下一计划点。
 *
 * @param[in,out] task 待补记位已置位的任务，调用方持有调度锁。
 */
static inline void record_deferred_release(flyos_task_t *task)
{
    uint64_t release_us    = task->next_release_us;
    task->next_release_us += task->period_us;
    record_release(task, release_us);
    releases.deferred_mask &= ~task->ready_bit;
}

/**
 * @brief 在扫描或读取快照前补齐全部实例。单次派发只补记选中的任务。
 */
static void record_deferred_releases(void)
{
    while (releases.deferred_mask != 0U) {
        unsigned priority = (unsigned)__builtin_ctz(releases.deferred_mask);
        record_deferred_release(&task_pool[task_index_by_priority[priority]]);
    }
}

/**
 * @brief 接纳最近一轮或跳过重叠释放。
 *
 * @param[in,out] task 周期非零的可信用户任务，调用者已串行化状态。
 * @param[in] now_us 本次统一采样的绝对微秒。
 * @return 新接纳实例的就绪位，其余情况为零。
 * @note READY 保留旧实例，完成等待须在转 WAITING 前结算释放点。
 */
static inline __attribute__((always_inline)) uint32_t task_release_due(flyos_task_t *task, uint64_t now_us)
{
    if (now_us < task->next_release_us) {
        return 0U;
    }

    uint64_t release_us  = task->next_release_us;
    uint64_t lateness_us = now_us - release_us;
#if FLYOS_SAFETY_ENABLE
    /* 监督先核对最早计划点。重叠或跨周期时，拒绝推进。 */
    bool missed = task->state == TASK_READY || lateness_us >= task->period_us;
    accept_task_release(task->priority, release_us, missed);
    task->next_release_us = time_add_checked(release_us, task->period_us);
#else
    /* 通用构型推进至最近的计划点。已有实例时，本次释放也计入跳过数。 */
    uint64_t periods_elapsed = 0U;
    if (lateness_us >= task->period_us) {
        periods_elapsed  = lateness_us / task->period_us;
        release_us      += periods_elapsed * task->period_us;
    }
    task->next_release_us = time_add_checked(release_us, task->period_us);
    if (task->state == TASK_READY) {
        task->timing.missed_releases =
            counter_add_saturated(task->timing.missed_releases, periods_elapsed + 1U);
        return 0U;
    }
    task->timing.missed_releases = counter_add_saturated(task->timing.missed_releases, periods_elapsed);
#endif

    record_release(task, release_us);
    /* 下次计划点严格晚于当前采样，仅较短的截止可能已经错过。 */
    if (task->relative_deadline_us < task->period_us) {
        task_check_deadline(task, now_us);
    }
    return task->ready_bit;
}

/* --------------------------------------------------------------------------------- */
/* 周期表与逐项扫描 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 启动前按周期和相位生成释放表，公共周期超出容量时保留扫描模式。
 */
static void build_release_table(void)
{
    uint32_t length = 1U;
    memset(&releases, 0, sizeof(releases));

    for (size_t task_index = FIRST_USER_INDEX; task_index < task_count; ++task_index) {
        const flyos_task_t *task   = &task_pool[task_index];
        uint32_t            period = (uint32_t)(task->period_us / FLYOS_TICK_US);
        if (period > RELEASE_TABLE_TICKS) {
            return;
        }

        /* 每次增加一个已有公共周期，限制中间值，避免直接连乘溢出。 */
        uint32_t step = length;
        while (length % period != 0U) {
            length += step;
            if (length > RELEASE_TABLE_TICKS) {
                return;
            }
        }

        uint32_t phase    = (uint32_t)(task->phase_us / FLYOS_TICK_US);
        uint32_t deadline = (uint32_t)(task->relative_deadline_us / FLYOS_TICK_US);
        for (uint32_t tick = 0U; tick < RELEASE_TABLE_TICKS; ++tick) {
            uint32_t age = (tick + period - phase) % period;
            if (age == 0U) {
                releases.rows[tick].due_mask |= (uint8_t)task->ready_bit;
            } else if (age >= deadline) {
                releases.rows[tick].deadline_mask |= (uint8_t)task->ready_bit;
            }
        }
    }
    releases.length = (uint8_t)length;
}

/**
 * @brief 核对下一计划点，标记可以按表批量释放的任务。
 *
 * @param[in] task 已完成本轮结算的任务。跨拍或监督期限不符时留给逐项扫描。
 */
static void prepare_next_release(const flyos_task_t *task)
{
    if (releases.length == 0U || task->state != TASK_WAITING) {
        return;
    }
    uint64_t next_release_us = task->next_release_us;
    if (next_release_us < releases.next_tick_us ||
        next_release_us - releases.next_tick_us >= task->period_us) {
        return;
    }
    if (UINT64_MAX - next_release_us < task->period_us) {
        return;
    }
    if (!safety_release_matches(task->priority, next_release_us)) {
        return;
    }
    releases.prepared_mask |= task->ready_bit;
}

/**
 * @brief 按创建顺序结算逾期和重叠释放，再为下一拍重建预备位。
 *
 * @param[in] now_us 当前节拍的逻辑时间，单位为微秒。
 */
static __attribute__((noinline)) void release_by_scan(uint64_t now_us)
{
    record_deferred_releases();
    releases.prepared_mask = 0U;
    if (releases.length != 0U && now_us >= releases.next_tick_us) {
        /* 常见跨拍只用 32 位除法。超长间断后按绝对时间扫描。 */
        uint64_t late_us = now_us - releases.next_tick_us;
        if (late_us <= UINT32_MAX && now_us <= UINT64_MAX - FLYOS_TICK_US) {
            uint32_t steps         = (uint32_t)late_us / FLYOS_TICK_US + 1U;
            releases.cursor        = (uint8_t)((releases.cursor + steps) % releases.length);
            releases.next_tick_us += (uint64_t)steps * FLYOS_TICK_US;
        } else {
            releases.length = 0U;
        }
    }
    for (size_t task_index = FIRST_USER_INDEX; task_index < task_count; ++task_index) {
        flyos_task_t *task = &task_pool[task_index];
        task_check_deadline(task, now_us);

        uint32_t released_bit = task_release_due(task, now_us);
        ready_mask |= released_bit;
        prepare_next_release(task);
    }
}

/**
 * @brief 按绝对拍点发布一组任务，需逐个核对时交给有界扫描。
 *
 * @param[in] now_us 本次节拍临界区内的逻辑采样，单位为微秒。
 */
static void release_periodic_tasks(uint64_t now_us)
{
    /* 提前到达时无符号差回绕，和跨拍一样交给扫描路径。 */
    bool table_valid = releases.length != 0U && releases.next_tick_us <= UINT64_MAX - FLYOS_TICK_US;
    if (!table_valid || now_us - releases.next_tick_us >= FLYOS_TICK_US) {
        release_by_scan(now_us);
        return;
    }

    /* 到期计划尚未核对，或有活动实例需要检查截止时，按创建顺序扫描。 */
    release_row_t row = releases.rows[releases.cursor];
    if ((row.due_mask & ~releases.prepared_mask) != 0U || (row.deadline_mask & ready_mask) != 0U) {
        release_by_scan(now_us);
        return;
    }

    releases.next_tick_us += FLYOS_TICK_US;
    ++ releases.cursor;
    if (releases.cursor == releases.length) {
        releases.cursor = 0U;
    }

    /* 在同一调度临界区发布。实例的时间和计数留到选中或查询时补齐。 */
    releases.prepared_mask &= ~(uint32_t)row.due_mask;
    releases.deferred_mask |= row.due_mask;
    ready_mask             |= row.due_mask;
    safety_accept_batch(row.due_mask);
}

/* --------------------------------------------------------------------------------- */
/* 就绪任务选择 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 在调度临界区选出最高优先级任务，并补齐该实例的释放记录。
 *
 * @return 已注册的就绪任务。索引或就绪状态异常时返回 NULL。
 */
static flyos_task_t *select_ready_task(void)
{
    if (ready_mask == 0U) {
        return NULL;
    }
    uint32_t priority = (uint32_t)__builtin_ctz(ready_mask);
    if (priority >= FLYOS_MAX_TASKS) {
        return NULL;
    }
    uint8_t task_index = task_index_by_priority[priority];
    if (task_index >= task_count) {
        return NULL;
    }
    flyos_task_t *next = &task_pool[task_index];
    if (next->priority != priority) {
        return NULL;
    }

    /* 就绪位先于实例状态发布，先补记本拍释放再检查 READY。 */
    if (__builtin_expect((releases.deferred_mask & next->ready_bit) != 0U, 1)) {
        record_deferred_release(next);
    }
    if (next->state != TASK_READY) {
        return NULL;
    }
    return next;
}

/* ================================================================================= */
/* 异常入口与现场切换 */
/* ================================================================================= */

/**
 * @brief 建立统一基准并释放首轮任务。
 */
void flyos_context_start(void)
{
    if (!initialized || started) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    /* 在 START SVC 内紧随基准启动计数，避免监督装载耗时推迟每个节拍。 */
    kernel_clock.epoch_us = flyos_clock_sample();
    flyos_port_start_tick();
    start_supervision(kernel_clock.epoch_us);
    if (kernel_clock.epoch_us > UINT64_MAX - FLYOS_TICK_US) {
        releases.length = 0U;
    }
    releases.next_tick_us = kernel_clock.epoch_us + FLYOS_TICK_US;
    releases.cursor       = releases.length > 1U ? 1U : 0U;
    for (size_t task_index = FIRST_USER_INDEX; task_index < task_count; ++task_index) {
        flyos_task_t *task    = &task_pool[task_index];
        task->next_release_us = time_add_checked(kernel_clock.epoch_us, task->phase_us);

        uint32_t released_bit = task_release_due(task, kernel_clock.epoch_us);
        ready_mask |= released_bit;
        prepare_next_release(task);
    }
    started = true;
    flyos_context_switch();
}

/**
 * @brief 在节拍临界区内发布到期任务，并把调度请求交给异常出口。
 */
void flyos_systick_handler(void)
{
    if (!started) {
        flyos_port_context_fault();
    }

    uint32_t level = flyos_port_enter_tick();
    flyos_port_domains_check();

    uint64_t now_us = flyos_clock_sample();
    publish_tick_time(now_us);
    release_periodic_tasks(now_us);

    /* 等待接口解锁后可能先进入节拍，此时原任务可能已转为 WAITING。 */
    uint32_t higher_mask = current_task->ready_bit - 1U;
    bool     reschedule  = current_task->state != TASK_READY || (ready_mask & higher_mask) != 0U;
    flyos_port_exit_tick(level, reschedule);
}

/**
 * @brief 在调度临界区内选择可信现场，并将预算交接到下一任务。
 *
 * @return 任务池持有的现场。候选无效或栈保护字损坏时进入对应故障出口。
 */
flyos_context_t *flyos_context_switch(void)
{
    flyos_task_t *next = select_ready_task();
    if (next == NULL) {
        flyos_port_context_fault();
    }
    if (!task_stack_intact(next)) {
        flyos_port_frame_fault();
    }

    /* START 之前只借用 idle 现场核查端口启动条件。 */
    if (!started) {
        current_task = next;
        return &next->context;
    }

    if (next->priority != FLYOS_IDLE_PRIORITY) {
        uint64_t now_us = flyos_clock_sample();
        task_check_deadline(next, now_us);

        /* 抢占后的恢复沿用本轮首次派发记录。 */
        if (!next->dispatched) {
            uint64_t delay_us = now_us - next->timing.release_us;
            if (delay_us > next->timing.max_start_delay_us) {
                next->timing.max_start_delay_us = delay_us;
            }
            next->dispatched = true;
        }
    }

    budget_switch_to(next->priority);
    current_task = next;
    return &next->context;
}

/* --------------------------------------------------------------------------------- */
/* 当前现场与存储边界 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 向端口借出可信父现场。
 *
 * @return 尚未选择任务返回 NULL，栈损坏进入 FRAME 故障。
 */
flyos_context_t *flyos_context_current(void)
{
    if (current_task == NULL) {
        return NULL;
    }
    if (!task_stack_intact(current_task)) {
        flyos_port_frame_fault();
    }
    return &current_task->context;
}

/**
 * @brief 向端口借出当前可信 owner。
 *
 * @return 启动后返回当前任务，启动前返回 NULL。
 */
flyos_task_t *flyos_context_owner(void)
{
    return started ? current_task : NULL;
}

/**
 * @brief 在调度和域期限检查之间共享单调采样历史。
 *
 * @return 当前绝对微秒。
 * @note 调用者已串行化采样。相同微秒内的多次读取允许相等。
 */
uint64_t flyos_clock_sample(void)
{
    uint64_t now_us = kernel_clock.now_us();
    if (now_us < kernel_clock.sampled_us) {
        flyos_port_protection_fault(FLYOS_FAULT_CLOCK);
    }
    kernel_clock.sampled_us = now_us;
    return now_us;
}

/**
 * @brief 检查候选与任务栈、guard 及内核元数据是否相交。
 *
 * @param[in] begin 候选半开区间起点。
 * @param[in] end 候选半开区间终点。
 * @return true 为相交或无效范围。
 */
bool flyos_task_storage_overlaps(uintptr_t begin, uintptr_t end)
{
    if (begin >= end) {
        return true;
    }
    for (size_t task_index = 0U; task_index < task_count; ++task_index) {
        const flyos_task_t *task = &task_pool[task_index];
        uintptr_t           low  = task->stack_base - task->context.guard_size;
        if (begin < task->stack_base + task->stack_size && low < end) {
            return true;
        }
    }
#if FLYOS_SAFETY_ENABLE
    if (safety_storage_overlaps(begin, end)) {
        return true;
    }
#endif
    const flyos_memory_range_t metadata[] = {
        { (uintptr_t)task_pool,              (uintptr_t)(task_pool + FLYOS_MAX_TASKS)              },
        { (uintptr_t)&task_count,            (uintptr_t)(&task_count + 1)                          },
        { (uintptr_t)&releases,              (uintptr_t)(&releases + 1)                            },
        { (uintptr_t)&ready_mask,            (uintptr_t)(&ready_mask + 1)                          },
        { (uintptr_t)task_index_by_priority, (uintptr_t)(task_index_by_priority + FLYOS_MAX_TASKS) },
        { (uintptr_t)&current_task,          (uintptr_t)(&current_task + 1)                        },
        { (uintptr_t)&kernel_clock,          (uintptr_t)(&kernel_clock + 1)                        },
        { (uintptr_t)&initialized,           (uintptr_t)(&initialized + 1)                         },
        { (uintptr_t)&started,               (uintptr_t)(&started + 1)                             },
    };
    for (size_t index = 0U; index < sizeof(metadata) / sizeof(metadata[0]); ++index) {
        if (begin < metadata[index].end && metadata[index].begin < end) {
            return true;
        }
    }
    return false;
}

#if FLYOS_SAFETY_ENABLE

/* --------------------------------------------------------------------------------- */
/* 监督计划与任务身份 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 将按句柄提交的硬限写入对应的优先级槽。
 *
 * @param[in] limits 调用期间可读的硬限表，每个用户任务一项。
 * @param[in] count 表项数，须与已注册的用户任务数相等。
 * @param[out] plan 调用方清零的 FLYOS_IDLE_PRIORITY 个槽，失败时整表丢弃。
 * @return 启动前所有任务均匹配且硬限有效时返回 true，否则返回 false。
 */
bool flyos_task_read_limits(const flyos_limit_t *limits, size_t count, task_limit_t *plan)
{
    if (!initialized || started) {
        return false;
    }
    if (count != task_count - FIRST_USER_INDEX) {
        return false;
    }
    for (size_t index = 0U; index < count; ++index) {
        const flyos_task_t *task          = limits[index].task;
        uint32_t            hard_limit_us = limits[index].hard_limit_us;
        if (!task_registered(task) || task->priority >= FLYOS_IDLE_PRIORITY) {
            return false;
        }
        task_limit_t *slot = &plan[task->priority];
        if (slot->period_us != 0U || task->period_us > FLYOS_MONITOR_MAX_PERIOD) {
            return false;
        }
        if (hard_limit_us == 0U || hard_limit_us > task->relative_deadline_us) {
            return false;
        }
        slot->period_us     = (uint32_t)task->period_us;
        slot->phase_us      = (uint32_t)task->phase_us;
        slot->hard_limit_us = hard_limit_us;
    }
    return true;
}

/**
 * @brief 查询 START SVC 是否已经建立时间基准并处理首轮释放。
 *
 * @return 已完成启动登记时返回 true，初始化或启动准备期间返回 false。
 */
bool flyos_kernel_started(void)
{
    return started;
}

/**
 * @brief 取得当前可信父任务的静态优先级。
 *
 * @return 所属用户任务的优先级。未选择任务或当前为 idle 时进入上下文故障。
 */
uint32_t flyos_current_user_priority(void)
{
    if (current_task == NULL || current_task->priority >= FLYOS_IDLE_PRIORITY) {
        flyos_port_context_fault();
    }
    return current_task->priority;
}
#endif /* FLYOS_SAFETY_ENABLE */

/* ================================================================================= */
/* 内核启动与系统时间 */
/* ================================================================================= */

/**
 * @brief 冻结启动配置并建立 idle 任务。
 *
 * @param[in] config 启动配置，允许位于 idle 栈内。
 * @return true 成功，false 为配置或状态错误。
 */
bool flyos_kernel_init(const flyos_kernel_config_t *config)
{
    if (!flyos_port_thread_valid(true) || initialized) {
        return false;
    }
    if (config == NULL || config->now_us == NULL) {
        return false;
    }

    const flyos_kernel_config_t frozen = *config;
    if (!flyos_port_stack_valid(frozen.idle_stack_buffer, frozen.idle_stack_size,
                                frozen.idle_guard_buffer, frozen.idle_guard_size)) {
        return false;
    }
    if (!flyos_port_configure(&frozen)) {
        return false;
    }

    const flyos_task_config_t idle = {
        .name         = "idle",
        .proc         = idle_proc,
        .param        = NULL,
        .stack_buffer = frozen.idle_stack_buffer,
        .stack_size   = frozen.idle_stack_size,
        .priority     = FLYOS_IDLE_PRIORITY,
        .guard_buffer = frozen.idle_guard_buffer,
        .guard_size   = frozen.idle_guard_size,
    };
    flyos_port_init();
    if (!task_prepare(&task_pool[IDLE_TASK_INDEX], &idle)) {
        return false;
    }
    task_index_by_priority[FLYOS_IDLE_PRIORITY] = IDLE_TASK_INDEX;
    ready_mask                                  = task_pool[IDLE_TASK_INDEX].ready_bit;
    task_count                                  = FIRST_USER_INDEX;
    kernel_clock.now_us                         = frozen.now_us;
    initialized                                 = true;
    return true;
}

/**
 * @brief 检查启动条件并进入 START SVC。
 *
 * @return 条件不满足返回 false，真实端口成功后不返回。
 */
bool flyos_kernel_start(void)
{
    if (!flyos_port_thread_valid(true) || !initialized) {
        return false;
    }
#if FLYOS_SAFETY_ENABLE
    if (!safety_configured()) {
        return false;
    }
#endif
    if (started || task_count <= FIRST_USER_INDEX) {
        return false;
    }
    for (size_t task_index = 0U; task_index < task_count; ++task_index) {
        if (!task_stack_intact(&task_pool[task_index])) {
            return false;
        }
    }
    build_release_table();
    /* 用户任务尚未释放，借用 idle 现场校验启动，真正的首任务在 START SVC 内选择。 */
    uint32_t level = flyos_port_enter_critical();
    flyos_context_switch();
    flyos_port_exit_critical(level);
    if (!flyos_port_start_ready()) {
        return false;
    }
    flyos_port_start_scheduler();
    return true;
}

/**
 * @brief 按单调时钟计算经过的 tick。
 *
 * @return 启动后模 2^32 的 tick 数，启动前为 0。
 */
flyos_tick_t flyos_kernel_get_ticks(void)
{
    uint32_t     level = flyos_port_enter_critical();
    flyos_tick_t ticks = 0U;
    if (started) {
        uint64_t now_us = flyos_clock_sample();
        ticks           = (flyos_tick_t)((now_us - kernel_clock.epoch_us) / FLYOS_TICK_US);
    }
    flyos_port_exit_critical(level);
    return ticks;
}

/* --------------------------------------------------------------------------------- */
/* 周期任务 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 构造一个静态周期任务，成功后才公布它的池下标。
 *
 * @param[in] config 创建期间可读。名称、栈和入口上下文的生命周期覆盖系统运行期。
 * @return 成功返回任务池内的永久句柄，阶段、配置或栈校验失败返回 NULL。
 */
flyos_task_t *flyos_task_create(const flyos_task_config_t *config)
{
    if (!flyos_port_thread_valid(false) || !initialized) {
        return NULL;
    }
    if (started || config == NULL) {
        return NULL;
    }
#if FLYOS_SAFETY_ENABLE
    if (safety_configured()) {
        return NULL;
    }
#endif

    /* 允许调用方把描述放在将要填充的任务栈内。 */
    const flyos_task_config_t frozen = *config;
    if (frozen.name == NULL || frozen.proc == NULL) {
        return NULL;
    }
    if (frozen.priority >= FLYOS_IDLE_PRIORITY || task_count >= FLYOS_MAX_TASKS) {
        return NULL;
    }

    if (frozen.period_ticks == 0U || frozen.period_ticks > (flyos_tick_t)FLYOS_MAX_PERIOD_TICKS) {
        return NULL;
    }
    if (frozen.phase_ticks >= frozen.period_ticks) {
        return NULL;
    }
    if (frozen.deadline_ticks == 0U || frozen.deadline_ticks > frozen.period_ticks) {
        return NULL;
    }

    if (!flyos_port_stack_valid(frozen.stack_buffer, frozen.stack_size,
                                frozen.guard_buffer, frozen.guard_size)) {
        return NULL;
    }
    for (size_t task_index = 0U; task_index < task_count; ++task_index) {
        if (task_pool[task_index].priority == frozen.priority) {
            return NULL;
        }
    }

    flyos_task_t *task = &task_pool[task_count];
    if (!task_prepare(task, &frozen)) {
        return NULL;
    }

    task_index_by_priority[frozen.priority] = (uint8_t)task_count;
    ++ task_count;
    return task;
}

/**
 * @brief 读取当前运行任务身份。
 *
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
 * @brief 提交当前实例，等到严格更晚的计划点再运行。
 *
 * @retval FLYOS_OK 当前实例已经提交，任务在后续释放后恢复。
 * @retval FLYOS_STATE 调用上下文、任务身份或域状态不允许等待。
 */
flyos_status_t flyos_task_wait_period(void)
{
    if (!flyos_port_thread_valid(true) || !started) {
        return FLYOS_STATE;
    }
    if (current_task == NULL) {
        return FLYOS_STATE;
    }
    if (current_task->priority == FLYOS_IDLE_PRIORITY || current_task->state != TASK_READY) {
        return FLYOS_STATE;
    }
    if (flyos_port_domain_active(current_task)) {
        return FLYOS_STATE;
    }

    uint32_t      level  = flyos_port_enter_critical();
    flyos_task_t *task   = current_task;
    uint64_t      now_us = flyos_clock_sample();
    task_check_deadline(task, now_us);
    commit_task_completion(task->priority, now_us);
    task->timing.completion_count = counter_add_saturated(task->timing.completion_count, 1U);

    /* 旧实例仍为 READY，先结算已到的释放点，避免把重叠当成新实例。 */
    (void)task_release_due(task, now_us);
    ready_mask  &= ~task->ready_bit;
    task->state  = TASK_WAITING;
    prepare_next_release(task);
    flyos_port_exit_critical(level);

    flyos_port_yield();
    return FLYOS_OK;
}

/* --------------------------------------------------------------------------------- */
/* 任务诊断 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 读取最近已发布的周期实例快照。
 *
 * @param[in] task 已创建的任务句柄。
 * @param[out] out 非空输出，失败时保持原值。
 * @return true 取得副本，false 为首轮未发布或参数、调用上下文无效。
 */
bool flyos_task_get_period(const flyos_task_t *task, flyos_task_period_t *out)
{
    if (out == NULL) {
        return false;
    }
    if (!flyos_port_thread_valid(false) || !started) {
        return false;
    }

    uint32_t level = flyos_port_enter_critical();
    record_deferred_releases();

    /* 计数饱和，零只可能是 idle 或尚未释放的任务。 */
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
 * @brief 读取周期任务的时间统计，不结算新的释放或截止事件。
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
    if (!flyos_port_thread_valid(false) || !started) {
        return false;
    }

    uint32_t level = flyos_port_enter_critical();
    record_deferred_releases();

    bool valid = task_registered(task) && task->priority != FLYOS_IDLE_PRIORITY;
    if (valid) {
        *out = task->timing;
    }
    flyos_port_exit_critical(level);
    return valid;
}

/**
 * @brief 复制任务诊断并估算栈水位。
 *
 * @param[in] task 已创建的任务句柄。
 * @param[out] out 非空输出，失败时保持原值。
 * @return true 取得副本，false 为参数、身份或调用上下文拒绝。
 */
bool flyos_task_get_info(const flyos_task_t *task, flyos_task_info_t *out)
{
    if (out == NULL) {
        return false;
    }
    if (!flyos_port_thread_valid(false) || !initialized) {
        return false;
    }

    uint32_t level = flyos_port_enter_critical();
    record_deferred_releases();
    if (!task_registered(task)) {
        flyos_port_exit_critical(level);
        return false;
    }

    flyos_task_info_t snapshot = {
        .name          = task->name,
        .stack_begin   = task->stack_base,
        .stack_size    = task->stack_size,
        .saved_sp      = task->context.saved_sp,
        .priority      = task->priority,
        .ready         = task->state == TASK_READY,
        .domain_active = flyos_port_domain_active(task),
        .guard_intact  = task_stack_intact(task),
        .timing        = task->timing,
    };
    flyos_port_exit_critical(level);

    snapshot.stack_high_water_bytes = stack_high_water_bytes(&snapshot);
    *out                            = snapshot;
    return true;
}
