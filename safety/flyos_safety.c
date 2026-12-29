/**
 * @file flyos_safety.c
 * @brief 静态任务硬限、驻留预算、异源时钟监督与健康许可。
 */
#include "flyos_safety.h"
#include "flyos_port.h"

#include <assert.h>
#include <stdatomic.h>

/* ================================================================================= */
/* 监督窗口与计数范围 */
/* ================================================================================= */

/* 主机白盒测试直接驱动任务计划和时钟边界。 */
#ifdef FLYOS_MONITOR_HOST
#define SAFETY_LOCAL extern
#else
#define SAFETY_LOCAL static
#endif

/* 监督策略的配置范围。默认策略复用各项上限。 */
#define COMPARE_INTERVAL_MIN_US  50U
#define COMPARE_INTERVAL_MAX_US  250U
#define POLL_AGE_MAX_US          500U
#define TICK_GAP_MAX_US          1800U
#define REFERENCE_GAP_MIN_US     (2U * FLYOS_TICK_US)
#define REFERENCE_GAP_MAX_US     2500U
#define OUTPUT_AGE_MAX_US        1000U

/* 每拍产生一次参考事件，允许相邻事件偏移半拍。 */
#define REFERENCE_DELTA_MIN_TICKS (FLYOS_REFERENCE_TICKS / 2U)
#define REFERENCE_DELTA_MAX_TICKS (FLYOS_REFERENCE_TICKS + REFERENCE_DELTA_MIN_TICKS)

/* 每秒 1,000,000 微秒，按 ±10% 向外取整到单个参考计数。 */
#define REFERENCE_MIN_US_PER_TICK (900000U / FLYOS_REFERENCE_HZ)
#define REFERENCE_MAX_US_PER_TICK ((1100000U + FLYOS_REFERENCE_HZ - 1U) / FLYOS_REFERENCE_HZ)

static_assert(ATOMIC_INT_LOCK_FREE == 2 && sizeof(unsigned) == sizeof(uint32_t), "32-bit atomics required");
static_assert(FLYOS_TICK_RATE_HZ == 1000U, "Reallocate the supervision windows for a different tick rate");

static_assert(REFERENCE_DELTA_MAX_TICKS * REFERENCE_MAX_US_PER_TICK <= REFERENCE_GAP_MAX_US,
              "Reference interval exceeds the timeout");
static_assert(REFERENCE_DELTA_MIN_TICKS * REFERENCE_MIN_US_PER_TICK > FLYOS_REFERENCE_MARGIN_US,
              "Reference margin too large");
static_assert(FLYOS_REFERENCE_INTERVALS > 0U &&
                  FLYOS_REFERENCE_INTERVALS <= (UINT32_MAX - FLYOS_REFERENCE_MARGIN_US) / REFERENCE_GAP_MAX_US,
              "Reference window exceeds the counter range");
static_assert(FLYOS_COMPARE_INTERVAL_US >= COMPARE_INTERVAL_MIN_US &&
                  FLYOS_COMPARE_INTERVAL_US <= COMPARE_INTERVAL_MAX_US,
              "Invalid compare interval");
static_assert(FLYOS_RECOVERY_RESERVE_US > FLYOS_COMPARE_INTERVAL_US &&
                  FLYOS_RECOVERY_RESERVE_US <= FLYOS_MONITOR_MAX_PERIOD,
              "Invalid recovery reserve");

/* ================================================================================= */
/* 监督状态类型 */
/* ================================================================================= */

/* 用无锁的 32 位原子量发布进度，比较中断不能等待被它抢占的任务。 */
typedef _Atomic(uint32_t) published_t;

/* 快速监督根据该状态决定超时后停止系统还是请求退出受限域。 */
typedef enum {
    DOMAIN_INACTIVE,           /* 未接纳受限调用。 */
    DOMAIN_TIMEOUT_FATAL,      /* 未建立可信父现场，或调用不允许丢弃。 */
    DOMAIN_TIMEOUT_RECOVERABLE /* 允许超时转回冻结的可信父现场。 */
} domain_timeout_mode_t;

/* 一个非空闲优先级对应一个槽，所有时刻均取原始微秒计数低字。 */
typedef struct {
    uint32_t period_us;     /* 启动后只读，零表示槽未使用。 */
    uint32_t phase_us;      /* 首轮相位。 */
    uint32_t hard_limit_us; /* 任务相对硬限。 */

    published_t due_us;             /* 下一个必须完成的绝对原始时刻。 */
    published_t domain_deadline_us; /* 在活动标志之前发布的域期限。 */
    published_t timeout_mode;       /* 域监督状态，包含可信父任务收尾阶段。 */

    published_t completed; /* 已提交的实例代号。 */
    uint32_t    consumed;  /* 上轮许可已消费的实例代号。 */

    uint32_t residency_us;     /* 本轮已结算驻留，包含该段内的中断时间。 */
    uint32_t max_residency_us; /* 历次结算的单轮驻留峰值。 */
} task_safety_t;

/* 参考中断累加相邻采样间隔，累计到窗口末端后检查两路时钟的速率。 */
typedef struct {
    uint32_t    last_ticks;  /* 上次参考计数，参考 IRQ 独占。 */
    uint32_t    last_polls;  /* 上次参考 IRQ 看到的监督进度。 */
    uint32_t    total_ticks; /* 参考计数增量之和。 */
    uint32_t    total_us;    /* 主计数增量之和。 */
    uint32_t    intervals;   /* 已累计的参考间隔数。 */
    published_t valid;       /* 已完成至少一次两端点速率检查。 */
    bool        started;     /* 已有可比较的参考样本。 */
} reference_window_t;

/* 上次消费的进度。下一次许可需要各路监督和任务都提供新记录。 */
typedef struct {
    uint32_t tick_us;         /* 已消费的节拍。 */
    uint32_t reference_us;    /* 已消费的参考事件。 */
    uint32_t polls;           /* 已消费的比较进度。 */
    uint32_t output_sequence; /* 已消费的输出代号。 */
} lease_progress_t;

/* 当前驻留段的计时信息。先发布截止，再发布所属任务。 */
typedef struct {
    uint32_t    start_us;       /* 段起点减本轮已用时间，按低字回绕。 */
    published_t owner_plus_one; /* 驻留槽号加一，零表示没有活动预算。 */
    published_t deadline_us;    /* 当前段允许驻留到的绝对时刻。 */
} residency_budget_t;

/* 策略在启动前冻结，运行期由调度路径和两个监督中断分别发布进度。 */
typedef struct {
    task_safety_t tasks[FLYOS_IDLE_PRIORITY]; /* 以静态优先级索引。 */
    uint32_t      pending_mask;               /* 已接纳、未完成的监督槽位图。 */
    uint32_t      clock_offset_us;            /* 逻辑时间低字到原始计数的偏移。 */

    published_t last_tick_us;      /* 最近一次正常调度采样。 */
    published_t last_reference_us; /* 最近一次参考事件的主时间。 */
    published_t last_poll_us;      /* 最近一次完整快速检查的原始时间。 */
    published_t poll_count;        /* 比较中断的进度，单写者。 */

    reference_window_t reference; /* 参考 IRQ 独占计数窗口，许可路径只读已发布的校验结果。 */
    lease_progress_t   lease;     /* 上次发放许可或确认隔离时消费的进度。 */

    flyos_safety_policy_t policy;           /* 启动前冻结的监督窗口。 */
    uint32_t              min_slack_us;     /* 自启动以来最小的完成余量。 */
    uint32_t              quarantined_mask; /* 已隔离域掩码。 */
    uint32_t              accepted_mask;    /* 已获许可的隔离集合，不清除隔离位。 */

    residency_budget_t budget;     /* 调度器结算，监督中断按所属槽核对期限。 */
    bool               configured; /* 监督策略与任务限额已经冻结。 */
    bool               armed;      /* 仅在启动成功后允许服务。 */
} safety_state_t;

/* 监督状态常驻特权区，任务与中断通过已发布字段交换进度。 */
static FLYOS_PRIVILEGED_DATA safety_state_t safety;

/* ================================================================================= */
/* 监督策略与限额校验 */
/* ================================================================================= */

/**
 * @brief 在提交策略前逐项核对监督窗口及其相互约束。
 *
 * @param[in] policy 待校验的微秒窗口表，校验期间须保持稳定。
 * @return 所有窗口都在允许范围内返回 true，空指针或越界返回 false。
 */
static bool policy_valid(const flyos_safety_policy_t *policy)
{
    if (policy == NULL) {
        return false;
    }
    if (policy->compare_us < COMPARE_INTERVAL_MIN_US ||
        policy->compare_us > COMPARE_INTERVAL_MAX_US) {
        return false;
    }
    if (policy->poll_age_us <= policy->compare_us || policy->poll_age_us > POLL_AGE_MAX_US) {
        return false;
    }
    if (policy->tick_gap_us <= FLYOS_TICK_US || policy->tick_gap_us > TICK_GAP_MAX_US) {
        return false;
    }
    if (policy->reference_gap_us < REFERENCE_GAP_MIN_US ||
        policy->reference_gap_us > REFERENCE_GAP_MAX_US) {
        return false;
    }
    if (policy->output_age_us == 0U || policy->output_age_us > OUTPUT_AGE_MAX_US) {
        return false;
    }
    return policy->recovery_us > policy->compare_us && policy->recovery_us <= FLYOS_MONITOR_MAX_PERIOD;
}

/**
 * @brief 逐项检查驻留预算，并从有效任务生成允许配置的优先级集合。
 *
 * @param[in] plan 按优先级排列的 FLYOS_IDLE_PRIORITY 个槽，空槽硬限为零。
 * @param[in] policy 已核对监督窗口的非空策略。
 * @return 预算均在硬限内且降级位只指向已配置任务时返回 true，否则返回 false。
 */
static bool limits_valid(const task_limit_t *plan, const flyos_safety_policy_t *policy)
{
    uint32_t configured = 0U;
    for (uint32_t priority = 0U; priority < FLYOS_IDLE_PRIORITY; ++priority) {
        if (policy->budget_us[priority] > plan[priority].hard_limit_us) {
            return false;
        }
        if (plan[priority].hard_limit_us != 0U) {
            configured |= 1UL << priority;
        }
    }
    return (policy->degraded_mask & ~configured) == 0U;
}

/**
 * @brief 核对优先级和槽的注册状态。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @return 对应的常驻监督槽。优先级无效或槽未配置时进入配置故障。
 */
static task_safety_t *task_safety_for(uint32_t slot)
{
    if (slot >= FLYOS_IDLE_PRIORITY || safety.tasks[slot].period_us == 0U) {
        flyos_monitor_trip(FLYOS_TRIP_SETUP, FLYOS_MONITOR_SYSTEM);
    }
    return &safety.tasks[slot];
}

/**
 * @brief 在启动前登记一个未占用的监督槽。
 *
 * @param[in] slot 用户任务的静态优先级。
 * @param[in] period_us 周期，范围为 1 至 FLYOS_MONITOR_MAX_PERIOD 微秒。
 * @param[in] phase_us 首轮相位，须小于周期。
 * @param[in] hard_limit_us 相对计划释放的完成硬限，须非零且不大于周期。
 * @note 重复登记、参数越界或启动后调用均触发配置故障。
 */
SAFETY_LOCAL void configure_task_limit(uint32_t slot, uint32_t period_us, uint32_t phase_us, uint32_t hard_limit_us)
{
    if (slot >= FLYOS_IDLE_PRIORITY || safety.armed) {
        flyos_monitor_trip(FLYOS_TRIP_SETUP, FLYOS_MONITOR_SYSTEM);
    }
    task_safety_t *task = &safety.tasks[slot];
    if (task->period_us != 0U) {
        flyos_monitor_trip(FLYOS_TRIP_SETUP, FLYOS_MONITOR_SYSTEM);
    }
    if (period_us > FLYOS_MONITOR_MAX_PERIOD || phase_us >= period_us) {
        flyos_monitor_trip(FLYOS_TRIP_SETUP, FLYOS_MONITOR_SYSTEM);
    }
    if (hard_limit_us == 0U || hard_limit_us > period_us) {
        flyos_monitor_trip(FLYOS_TRIP_SETUP, FLYOS_MONITOR_SYSTEM);
    }

    task->period_us     = period_us;
    task->phase_us      = phase_us;
    task->hard_limit_us = hard_limit_us;
}

/* --------------------------------------------------------------------------------- */
/* 原始计数与参考时钟 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 按半空间规则比较原始计数，允许低字回绕。
 *
 * @param[in] now_us 当前原始微秒计数。
 * @param[in] due_us 目标计数，与当前时刻之差必须小于半个计数空间。
 * @return 已到或已过期限返回 true，尚未到期返回 false。
 */
static bool raw_time_reached(uint32_t now_us, uint32_t due_us)
{
    return now_us - due_us <= INT32_MAX;
}

/**
 * @brief 用启动时冻结的偏移换算计划点或采样值，不读取硬件时钟。
 *
 * @param[in] logical_us 逻辑时钟的绝对微秒时刻。
 * @return 对应的原始计数低字，按 32 位无符号加法自然回绕。
 */
static uint32_t to_counter_us(uint64_t logical_us)
{
    return (uint32_t)logical_us + safety.clock_offset_us;
}

/**
 * @brief 将逻辑时钟换算到原始计数坐标，核对两次采样的偏差。
 *
 * @param[in] logical_us 刚取得的绝对微秒时刻。
 * @return 偏差在容限内时返回原始计数，超限则进入时钟故障。
 */
static uint32_t read_checked_counter(uint64_t logical_us)
{
    static const uint32_t max_skew_us = 200U;

    uint32_t raw_us      = flyos_monitor_counter();
    uint32_t expected_us = to_counter_us(logical_us);
    /* 按模 2^32 将双向容差平移到从零开始的闭区间。 */
    if (raw_us - expected_us + max_skew_us > 2U * max_skew_us) {
        flyos_monitor_trip(FLYOS_TRIP_CLOCK, FLYOS_MONITOR_SYSTEM);
    }
    return raw_us;
}

/**
 * @brief 比较主计数增量与参考时钟允许的区间，每个窗口只计一次端点误差。
 *
 * @param[in] elapsed_ticks 已通过单间隔上下界检查的参考计数增量或其整窗累计值。
 * @param[in] elapsed_us 相同区间内主计数增加的微秒数。
 * @return 落在闭区间内返回 true，超出允许频偏返回 false。
 */
static bool reference_interval_valid(uint32_t elapsed_ticks, uint32_t elapsed_us)
{
    uint32_t minimum_us = elapsed_ticks * REFERENCE_MIN_US_PER_TICK - FLYOS_REFERENCE_MARGIN_US;
    uint32_t maximum_us = elapsed_ticks * REFERENCE_MAX_US_PER_TICK + FLYOS_REFERENCE_MARGIN_US;
    return elapsed_us >= minimum_us && elapsed_us <= maximum_us;
}

/* --------------------------------------------------------------------------------- */
/* 驻留预算 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 读取已发布的活动驻留段，到达预算截止时报告所属任务。
 *
 * @param[in] raw_us 当前原始微秒计数低字，可来自调度路径或快速监督中断。
 * @return 当前槽号加一，零表示没有活动段。单核调度器发布，监督中断只读。
 */
static inline uint32_t budget_check_deadline(uint32_t raw_us)
{
    uint32_t active = atomic_load_explicit(&safety.budget.owner_plus_one, memory_order_acquire);
    uint32_t due_us = atomic_load_explicit(&safety.budget.deadline_us, memory_order_relaxed);
    if (active != 0U && raw_time_reached(raw_us, due_us)) {
        flyos_monitor_trip(FLYOS_TRIP_BUDGET, active - 1U);
    }
    return active;
}

/**
 * @brief 在切离或可信完成时结束驻留段，累计本轮占用并更新峰值。
 *
 * @param[in] raw_us 交接点的原始微秒计数低字。调用方已串行化调度状态。
 * @note 本段包含嵌套中断时间。先检查期限再撤销活动标识，避免漏报恰好耗尽的预算。
 */
static inline __attribute__((always_inline)) void budget_charge_elapsed(uint32_t raw_us)
{
    uint32_t slot_plus_one       = budget_check_deadline(raw_us);
    safety.budget.owner_plus_one = 0U;
    if (slot_plus_one == 0U) {
        return;
    }

    task_safety_t *slot    = task_safety_for(slot_plus_one - 1U);
    uint32_t       used_us = raw_us - safety.budget.start_us;
    slot->residency_us     = used_us;
    slot->max_residency_us = used_us > slot->max_residency_us ? used_us : slot->max_residency_us;
}

/* --------------------------------------------------------------------------------- */
/* 许可进度 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 在许可发放或隔离确认后记下当前进度，防止同一批完成记录被重复使用。
 *
 * @note 调用方串行化许可与确认。输出序号只在真正发放许可时另行更新。
 */
static void consume_lease_progress(void)
{
    for (uint32_t slot = 0U; slot < FLYOS_IDLE_PRIORITY; ++slot) {
        safety.tasks[slot].consumed = safety.tasks[slot].completed;
    }
    safety.lease.tick_us      = safety.last_tick_us;
    safety.lease.reference_us = safety.last_reference_us;
    safety.lease.polls        = safety.poll_count;
}

/**
 * @brief 检查监督源和所有已配置任务相对上次消费点的进展。
 *
 * @param[in] raw_us 本次申请许可时的原始微秒计数低字。
 * @return 各项均已推进、未到期且无活动域时返回 true，否则返回 false。此处不消费进度。
 */
static bool lease_progress_valid(uint32_t raw_us)
{
    /* 每路监督都须推进，且新事件仍在各自的有效窗口内。 */
    if (safety.poll_count == safety.lease.polls ||
        raw_us - safety.last_poll_us >= safety.policy.poll_age_us) {
        return false;
    }
    if (safety.last_tick_us == safety.lease.tick_us ||
        safety.last_reference_us == safety.lease.reference_us) {
        return false;
    }
    if (raw_us - safety.last_tick_us >= safety.policy.tick_gap_us) {
        return false;
    }
    if (raw_us - safety.last_reference_us >= safety.policy.reference_gap_us) {
        return false;
    }

    for (uint32_t slot = 0U; slot < FLYOS_IDLE_PRIORITY; ++slot) {
        const task_safety_t *task = &safety.tasks[slot];
        if (task->period_us == 0U) {
            continue;
        }
        if (task->completed == task->consumed || raw_time_reached(raw_us, task->due_us)) {
            return false;
        }
        if (task->timeout_mode != DOMAIN_INACTIVE) {
            return false;
        }
    }
    return true;
}

/* ================================================================================= */
/* 调度器与监督状态 */
/* ================================================================================= */

/**
 * @brief 判断任务计划是否已冻结。
 *
 * @return 冻结完成时返回 true，此后创建任务会被拒绝。允许继续配置时返回 false。
 */
bool safety_configured(void)
{
    return safety.configured;
}

/**
 * @brief 校验候选范围与监督状态的存储边界。
 *
 * @param[in] begin 非空候选范围的起点。
 * @param[in] end 候选范围的结束地址，不含该字节。
 * @return 范围与监督状态重叠时返回 true，否则返回 false。
 */
bool safety_storage_overlaps(uintptr_t begin, uintptr_t end)
{
    return begin < (uintptr_t)(&safety + 1) && (uintptr_t)&safety < end;
}

/* --------------------------------------------------------------------------------- */
/* 启动、节拍与任务交接 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 将统一起点映射到原始时基，在首轮释放前建立所有截止。
 *
 * @param[in] epoch_us 内核启动时的绝对微秒时刻。
 * @note 只能启动一次。快速比较或参考时钟装载失败时禁止进入运行态。
 */
void start_supervision(uint64_t epoch_us)
{
    if (safety.armed || !safety.configured) {
        flyos_monitor_trip(FLYOS_TRIP_SETUP, FLYOS_MONITOR_SYSTEM);
    }
    if (safety.policy.compare_us == 0U) {
        flyos_monitor_trip(FLYOS_TRIP_SETUP, FLYOS_MONITOR_SYSTEM);
    }
    uint32_t raw_us = flyos_monitor_counter();
    safety.min_slack_us       = UINT32_MAX;
    safety.clock_offset_us    = raw_us - (uint32_t)epoch_us;
    safety.last_tick_us       = raw_us;
    safety.lease.tick_us      = raw_us;
    safety.last_reference_us  = raw_us;
    safety.lease.reference_us = raw_us;
    for (uint32_t slot = 0U; slot < FLYOS_IDLE_PRIORITY; ++slot) {
        task_safety_t *task = &safety.tasks[slot];
        task->due_us        = raw_us + task->phase_us + task->hard_limit_us;
    }

    if (!flyos_monitor_arm()) {
        flyos_port_stop_tick();
        flyos_monitor_trip(FLYOS_TRIP_SETUP, FLYOS_MONITOR_SYSTEM);
    }
    safety.armed = true;
}

/**
 * @brief 在发布新节拍前检查旧节拍的空窗。
 *
 * @param[in] now_us 本次调度采样的绝对微秒时刻。
 */
void publish_tick_time(uint64_t now_us)
{
    uint32_t raw_us = read_checked_counter(now_us);

    /* 运行期仅节拍处理器推进此时间戳，监督中断只读。 */
    uint32_t previous_us = atomic_load_explicit(&safety.last_tick_us, memory_order_relaxed);
    if (raw_us - previous_us >= safety.policy.tick_gap_us) {
        flyos_monitor_trip(FLYOS_TRIP_TICK, FLYOS_MONITOR_SYSTEM);
    }
    atomic_store_explicit(&safety.last_tick_us, raw_us, memory_order_release);
}

/**
 * @brief 由硬限反推计划释放点，与调度器给出的下一轮时间比较。
 *
 * @param[in] priority 用户任务的静态优先级。
 * @param[in] next_release_us 下一次计划释放的逻辑时间，单位为微秒。
 * @return 监督槽有效且时刻一致时返回 true，否则返回 false 并交给逐项扫描。
 */
inline bool safety_release_matches(uint32_t priority, uint64_t next_release_us)
{
    const task_safety_t *slot = &safety.tasks[priority];
    return slot->period_us != 0U && slot->due_us - slot->hard_limit_us == to_counter_us(next_release_us);
}

/**
 * @brief 在发布就绪位的临界区内登记本拍所有待完成任务。
 *
 * @param[in] due_mask 已通过下一轮计划检查的任务位图，零表示本拍没有释放。
 */
void safety_accept_batch(uint32_t due_mask)
{
    safety.pending_mask |= due_mask;
}

/**
 * @brief 接纳计划内的唯一实例，拒绝重放和跳过释放。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] scheduled_us 本轮计划释放的绝对微秒时刻。
 * @param[in] missed 有未完成实例或已跨过计划点时为 true。
 */
inline void accept_task_release(uint32_t slot, uint64_t scheduled_us, bool missed)
{
    task_safety_t *task = task_safety_for(slot);
    /* 监督表只在前一轮可信完成时推进。核对调度器提供的计划时刻，拒绝重放和跳代。 */
    if (missed || (safety.pending_mask & (1U << slot)) != 0U) {
        flyos_monitor_trip(FLYOS_TRIP_RELEASE, slot);
    }

    uint32_t release_us = to_counter_us(scheduled_us);
    if (release_us != task->due_us - task->hard_limit_us) {
        flyos_monitor_trip(FLYOS_TRIP_RELEASE, slot);
    }
    task->residency_us   = 0U;
    safety.pending_mask |= 1U << slot;
}

/**
 * @brief 在同一采样点结算旧任务，按剩余额度发布新任务的驻留期限。
 *
 * @param[in] priority 调度器已核对的静态优先级，允许 idle。
 */
void budget_switch_to(uint32_t priority)
{
    uint32_t raw_us = flyos_monitor_counter();
    budget_charge_elapsed(raw_us);
    if (priority == FLYOS_IDLE_PRIORITY) {
        return;
    }

    const task_safety_t *slot     = task_safety_for(priority);
    uint32_t             limit_us = safety.policy.budget_us[priority];
    if (limit_us != 0U) {
        /* 比较中断可能在两次写入之间到达，最后才发布所属槽。 */
        safety.budget.start_us = raw_us - slot->residency_us;
        uint32_t deadline_us   = safety.budget.start_us + limit_us;
        atomic_store_explicit(&safety.budget.deadline_us, deadline_us, memory_order_relaxed);
        atomic_store_explicit(&safety.budget.owner_plus_one, priority + 1U, memory_order_release);
    }
}

/**
 * @brief 在临界区内提交完成，按原计划推进一周期。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] now_us 本次调度采样的绝对微秒时刻。
 * @note 释放下界按逻辑时刻判定，原始读数用于偏差校验与硬限检查。
 *       域未收尾、实例不匹配或任一时基已到硬限，均不推进完成代号。
 */
void commit_task_completion(uint32_t slot, uint64_t now_us)
{
    task_safety_t *task          = task_safety_for(slot);
    uint32_t       due_us        = task->due_us;
    uint32_t       release_us    = due_us - task->hard_limit_us;
    uint32_t       completion_us = to_counter_us(now_us);

    /* 启动偏移包含两次取样的间隔。计划点与调度完成时刻须按同一坐标比较。 */
    if ((safety.pending_mask & (1U << slot)) == 0U ||
        !raw_time_reached(completion_us, release_us)) {
        flyos_monitor_trip(FLYOS_TRIP_RELEASE, slot);
    }
    if (task->timeout_mode != DOMAIN_INACTIVE) {
        flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
    }
    uint32_t raw_us = read_checked_counter(now_us);
    if (raw_time_reached(raw_us, due_us) || raw_time_reached(completion_us, due_us)) {
        flyos_monitor_trip(FLYOS_TRIP_TASK, slot);
    }
    budget_charge_elapsed(raw_us);
    uint32_t slack_us = due_us - raw_us;
    if (slack_us < safety.min_slack_us) {
        safety.min_slack_us = slack_us;
    }
    /* 先发布下一轮硬限，最后才让许可逻辑看见本轮完成。 */
    safety.pending_mask &= ~(1U << slot);
    task->residency_us   = 0U;
    task->due_us         = due_us + task->period_us;
    task->completed      = task->completed + 1U;
}

/* --------------------------------------------------------------------------------- */
/* 受限域预算与隔离 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 在发布域活动状态前，按父任务硬限截短域预算。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] remaining_us 域截止减去接纳时逻辑时刻的微秒数。
 * @param[in] sampled_us 读取逻辑时钟前取得的原始微秒计数。
 * @note 此时尚无可信父帧，超时按不可恢复故障处理。
 */
void flyos_domain_set_deadline(uint32_t slot, uint64_t remaining_us, uint32_t sampled_us)
{
    task_safety_t *task   = task_safety_for(slot);
    uint32_t       raw_us = flyos_monitor_counter();
    uint32_t       due_us = task->due_us;
    if ((safety.pending_mask & (1U << slot)) == 0U || raw_time_reached(raw_us, due_us)) {
        flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
    }
    if (remaining_us == 0U || task->timeout_mode != DOMAIN_INACTIVE) {
        flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
    }
    /* 域不能延长父任务的额度。 */
    task->domain_deadline_us =
        remaining_us < due_us - sampled_us ? sampled_us + (uint32_t)remaining_us : due_us;
    if (raw_time_reached(raw_us, task->domain_deadline_us)) {
        flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
    }
    task->timeout_mode = DOMAIN_TIMEOUT_FATAL;
}

/**
 * @brief 在可信父任务完成收尾时撤销必需域的期限。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @note 域未接纳或已经到期时进入域故障。
 */
void flyos_domain_clear_deadline(uint32_t slot)
{
    task_safety_t *task = task_safety_for(slot);
    if (task->timeout_mode == DOMAIN_INACTIVE) {
        flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
    }
    uint32_t raw_us = flyos_monitor_counter();
    if (raw_time_reached(raw_us, task->domain_deadline_us)) {
        flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
    }
    task->timeout_mode = DOMAIN_INACTIVE;
}

/**
 * @brief 检查父任务是否还有足够时间撤销域映射并完成可信收尾。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] remaining_us 域截止减去接纳时逻辑时刻的微秒数。
 * @param[in] sampled_us 读取逻辑时钟前取得的原始微秒计数。
 * @return 本轮活动且预算与恢复预留均能容纳时返回 true，否则返回 false。
 */
bool flyos_domain_has_recovery_time(uint32_t slot, uint64_t remaining_us, uint32_t sampled_us)
{
    const task_safety_t *task       = task_safety_for(slot);
    uint32_t             due_us     = task->due_us;
    uint32_t             reserve_us = safety.policy.recovery_us;
    if ((safety.pending_mask & (1U << slot)) == 0U || raw_time_reached(sampled_us, due_us)) {
        return false;
    }

    /* 先验证父任务余量，再扣除恢复预留，防止无符号下溢。 */
    uint32_t available_us = due_us - sampled_us;
    if (available_us <= reserve_us || remaining_us == 0U) {
        return false;
    }
    return remaining_us <= available_us - reserve_us;
}

/**
 * @brief 允许在域超时后切回已保存的可信父帧。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] parent_saved_us ENTER 保存可信父帧时的原始计数。
 * @note 交接前或恰在交接时到期，均按不可恢复的域故障处理。
 */
void flyos_domain_allow_recovery(uint32_t slot, uint32_t parent_saved_us)
{
    task_safety_t *task = task_safety_for(slot);
    if (task->timeout_mode != DOMAIN_TIMEOUT_FATAL ||
        raw_time_reached(parent_saved_us, task->domain_deadline_us)) {
        flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
    }
    task->timeout_mode = DOMAIN_TIMEOUT_RECOVERABLE;
}

/**
 * @brief 核对可丢弃域的原始计数截止点。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @return 到期返回 true，未到期返回 false。域状态错误时进入域故障。
 */
bool flyos_domain_deadline_expired(uint32_t slot)
{
    const task_safety_t *task = task_safety_for(slot);
    if (task->timeout_mode != DOMAIN_TIMEOUT_RECOVERABLE) {
        flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
    }
    uint32_t raw_us = flyos_monitor_counter();
    return raw_time_reached(raw_us, task->domain_deadline_us);
}

/**
 * @brief 收尾时再次检查截止，并保留本次启动内的隔离记录。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] rejected 端口已丢弃调用或逻辑时钟到期时为 true。
 * @return 必须隔离该域返回 true，仍可提交候选结果返回 false。
 */
bool flyos_domain_finish_recovery(uint32_t slot, bool rejected)
{
    bool expired    = flyos_domain_deadline_expired(slot);
    bool quarantine = expired || rejected;
    if (quarantine) {
        safety.quarantined_mask |= 1UL << slot;
    }
    safety.tasks[slot].timeout_mode = DOMAIN_INACTIVE;
    return quarantine;
}

/* ================================================================================= */
/* 监督中断入口 */
/* ================================================================================= */

/**
 * @brief 读取快速比较中断的重装间隔。
 *
 * @return 已冻结的间隔，单位为微秒。装载策略前为零。
 */
uint32_t flyos_monitor_interval(void)
{
    return safety.policy.compare_us;
}

/**
 * @brief 由快速比较中断按固定槽数检查节拍、参考事件与任务期限。
 *
 * @note 可丢弃域到期只请求调度。该中断不写调度表，不切换 MPU。
 */
void flyos_monitor_poll(void)
{
    uint32_t raw_us = flyos_monitor_counter();

    budget_check_deadline(raw_us);
    if (raw_us - safety.last_tick_us >= safety.policy.tick_gap_us) {
        flyos_monitor_trip(FLYOS_TRIP_TICK, FLYOS_MONITOR_SYSTEM);
    }
    if (raw_us - safety.last_reference_us >= safety.policy.reference_gap_us) {
        flyos_monitor_trip(FLYOS_TRIP_REFERENCE, FLYOS_MONITOR_SYSTEM);
    }
    for (uint32_t slot = 0U; slot < FLYOS_IDLE_PRIORITY; ++slot) {
        const task_safety_t *task = &safety.tasks[slot];
        if (task->period_us == 0U) {
            continue;
        }
        uint32_t timeout_mode = task->timeout_mode;
        if (timeout_mode != DOMAIN_INACTIVE && raw_time_reached(raw_us, task->domain_deadline_us)) {
            if (timeout_mode != DOMAIN_TIMEOUT_RECOVERABLE) {
                flyos_monitor_trip(FLYOS_TRIP_DOMAIN, slot);
            }
            /* 不在最高优先级检查中修改任务、MPU 或异常现场。 */
            flyos_port_pend_switch();
        }
        if (raw_time_reached(raw_us, task->due_us)) {
            flyos_monitor_trip(FLYOS_TRIP_TASK, slot);
        }
    }
    safety.last_poll_us = raw_us;
    safety.poll_count   = safety.poll_count + 1U;
}

/**
 * @brief 用相邻参考事件检查主计数速率及快速监督进度。
 *
 * @param[in] reference_ticks 参考计数器当前值，按 32 位无符号差计算增量。
 * @note 首次采样只建立基准，之后每个参考间隔都必须观察到新的比较进度。
 */
void flyos_monitor_reference(uint32_t reference_ticks)
{
    reference_window_t *window = &safety.reference;
    uint32_t            raw_us = flyos_monitor_counter();
    uint32_t            polls  = safety.poll_count;
    if (raw_us - safety.last_reference_us >= safety.policy.reference_gap_us) {
        flyos_monitor_trip(FLYOS_TRIP_REFERENCE, FLYOS_MONITOR_SYSTEM);
    }
    if (window->started) {
        uint32_t elapsed_ticks = reference_ticks - window->last_ticks;
        uint32_t elapsed_us    = raw_us - safety.last_reference_us;
        if (elapsed_ticks < REFERENCE_DELTA_MIN_TICKS ||
            elapsed_ticks > REFERENCE_DELTA_MAX_TICKS) {
            flyos_monitor_trip(FLYOS_TRIP_REFERENCE, FLYOS_MONITOR_SYSTEM);
        }
        if (!reference_interval_valid(elapsed_ticks, elapsed_us)) {
            flyos_monitor_trip(FLYOS_TRIP_REFERENCE, FLYOS_MONITOR_SYSTEM);
        }
        /* 单拍允许同步抖动。长窗仍只计两个端点的误差，防止持续频偏被逐拍容差掩盖。 */
        window->total_ticks += elapsed_ticks;
        window->total_us    += elapsed_us;
        ++window->intervals;
        if (window->intervals == FLYOS_REFERENCE_INTERVALS) {
            if (!reference_interval_valid(window->total_ticks, window->total_us)) {
                flyos_monitor_trip(FLYOS_TRIP_REFERENCE, FLYOS_MONITOR_SYSTEM);
            }
            window->total_ticks = 0U;
            window->total_us    = 0U;
            window->intervals   = 0U;
        }
        window->valid = true;
        if (polls == window->last_polls) {
            flyos_monitor_trip(FLYOS_TRIP_COMPARE, FLYOS_MONITOR_SYSTEM);
        }
    }
    window->last_ticks       = reference_ticks;
    window->last_polls       = polls;
    safety.last_reference_us = raw_us;
    window->started          = true;
}

/* ================================================================================= */
/* 监督策略配置 */
/* ================================================================================= */

/**
 * @brief 返回适用于 1 kHz 台架的监督策略。
 *
 * @return 可独立修改的策略副本，修改副本不会影响内核。
 */
flyos_safety_policy_t flyos_safety_default_policy(void)
{
    return (flyos_safety_policy_t){
        .compare_us       = FLYOS_COMPARE_INTERVAL_US,
        .poll_age_us      = POLL_AGE_MAX_US,
        .tick_gap_us      = TICK_GAP_MAX_US,
        .reference_gap_us = REFERENCE_GAP_MAX_US,
        .output_age_us    = OUTPUT_AGE_MAX_US,
        .recovery_us      = FLYOS_RECOVERY_RESERVE_US,
    };
}

/**
 * @brief 按优先级核对任务硬限，全部通过后才写入监督槽。
 *
 * @param[in] limits 调用期间可读的任务硬限表，每个非空闲任务恰有一项。
 * @param[in] count 表项数，必须与创建的用户任务数相同。
 * @param[in] policy 非空策略，校验通过后按值复制。
 * @return 整表冻结成功返回 true，时机错误、重复配置或参数非法返回 false。
 */
bool flyos_safety_configure_policy(const flyos_limit_t *limits, size_t count, const flyos_safety_policy_t *policy)
{
    if (!flyos_port_thread_valid(true) || safety.configured) {
        return false;
    }
    if (limits == NULL || count == 0U) {
        return false;
    }
    if (count > FLYOS_IDLE_PRIORITY) {
        return false;
    }

    /* 先在栈上按优先级排好计划，失败时调用方可以修正后重试。 */
    task_limit_t plan[FLYOS_IDLE_PRIORITY] = { 0 };
    if (!flyos_task_read_limits(limits, count, plan)) {
        return false;
    }
    if (!policy_valid(policy) || !limits_valid(plan, policy)) {
        return false;
    }

    for (uint32_t priority = 0U; priority < FLYOS_IDLE_PRIORITY; ++priority) {
        const task_limit_t *slot = &plan[priority];
        if (slot->period_us != 0U) {
            configure_task_limit(priority, slot->period_us, slot->phase_us, slot->hard_limit_us);
        }
    }
    safety.policy     = *policy;
    safety.configured = true;
    return true;
}

/**
 * @brief 采用默认台架策略配置全部任务硬限。
 *
 * @param[in] limits 调用期间可读的任务硬限表，每个非空闲任务恰有一项。
 * @param[in] count 表项数，必须与创建的用户任务数相同。
 * @return 配置成功返回 true，参数、时机或调用环境不符合要求返回 false。
 */
bool flyos_safety_configure(const flyos_limit_t *limits, size_t count)
{
    const flyos_safety_policy_t policy = flyos_safety_default_policy();
    return flyos_safety_configure_policy(limits, count, &policy);
}

/* --------------------------------------------------------------------------------- */
/* 健康快照与降级许可 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 在调度临界区复制任务状态，最后采样可独立推进的比较计数。
 *
 * @param[out] out 非空缓冲区，退出临界区后写入，失败时保持原值。
 * @return 已启动的特权线程取得快照时返回 true，否则返回 false。
 */
bool flyos_safety_get_health(flyos_safety_health_t *out)
{
    if (out == NULL || !flyos_kernel_started()) {
        return false;
    }
    if (!flyos_port_thread_valid(false)) {
        return false;
    }

    flyos_safety_health_t sample = { 0 };
    uint32_t              level  = flyos_port_enter_critical();

    sample.pending      = safety.pending_mask;
    sample.min_slack_us = safety.min_slack_us;
    sample.quarantined  = safety.quarantined_mask;
    sample.last_output  = safety.lease.output_sequence;
    sample.accepted     = safety.accepted_mask;
    for (uint32_t slot = 0U; slot < FLYOS_IDLE_PRIORITY; ++slot) {
        const task_safety_t *task = &safety.tasks[slot];
        if (task->period_us != 0U) {
            sample.configured             |= 1UL << slot;
            sample.completed[slot]        = task->completed;
            sample.max_residency_us[slot] = task->max_residency_us;
        }
    }
    sample.polls = safety.poll_count;
    flyos_port_exit_critical(level);

    *out = sample;
    return true;
}

/**
 * @brief 在调度临界区确认已获外部批准的降级范围，保留所有隔离位。
 *
 * @param[in] mask 本次启动已隔离的全部优先级位，须非零且属于允许降级的集合。
 * @return 新确认生效并消费既往进度时返回 true，调用环境或集合不符、重复确认时返回 false。
 */
bool flyos_safety_accept_isolation(uint32_t mask)
{
    if (!flyos_kernel_started() || !flyos_port_thread_valid(true)) {
        return false;
    }

    uint32_t level    = flyos_port_enter_critical();
    bool     accepted = false;
    if (mask != 0U && mask == safety.quarantined_mask) {
        accepted = mask != safety.accepted_mask && (mask & ~safety.policy.degraded_mask) == 0U;
    }
    if (accepted) {
        /* 降级后的首次许可必须使用新的任务进度。 */
        consume_lease_progress();
        safety.accepted_mask = mask;
    }
    flyos_port_exit_critical(level);
    return accepted;
}

/**
 * @brief 用同一次原始计数采样检查驻留预算、输出时效和任务进度。
 *
 * @param[in] output_sequence 严格递增的可信输出序号。
 * @param[in] produced_at_us 输出产生时的原始微秒计数低字。
 * @return 消费进度后返回 true，拒绝时返回 false。驻留预算耗尽触发故障。
 * @note 调用方已屏蔽可修改监督状态的中断。
 */
bool flyos_safety_take_lease(uint32_t output_sequence, uint32_t produced_at_us)
{
    uint32_t raw_us = flyos_monitor_counter();

    budget_check_deadline(raw_us);
    if (!safety.armed || safety.quarantined_mask != safety.accepted_mask) {
        return false;
    }
    if (safety.accepted_mask != 0U && !safety.reference.valid) {
        return false;
    }
    if (output_sequence <= safety.lease.output_sequence ||
        raw_us - produced_at_us >= safety.policy.output_age_us) {
        return false;
    }
    if (!lease_progress_valid(raw_us)) {
        return false;
    }

    /* 所有任务都通过后才消费进度，拒绝时不丢失其他槽的完成记录。 */
    consume_lease_progress();
    safety.lease.output_sequence = output_sequence;
    return true;
}
