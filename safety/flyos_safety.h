/**
 * @file flyos_safety.h
 * @brief 调度器与时限监督之间的任务计划和运行进度。
 *
 * 启动前按优先级冻结任务计划。运行期在调度临界区内登记释放、切换驻留预算、提交完成。
 * 调度器传入绝对逻辑时间，监督模块负责换算为原始计数。
 */
#ifndef FLYOS_SAFETY_H
#define FLYOS_SAFETY_H

#include "flyos.h"

#if FLYOS_SAFETY_ENABLE

/* ================================================================================= */
/* 任务计划类型 */
/* ================================================================================= */

/* 按优先级索引，周期为零的槽尚未登记。 */
typedef struct {
    uint32_t period_us;     /* 相邻计划释放点的间隔。 */
    uint32_t phase_us;      /* 首轮释放相对启动基准的偏移。 */
    uint32_t hard_limit_us; /* 从计划释放到可信完成的时限。 */
} task_limit_t;

/* ================================================================================= */
/* 调度器提供的任务信息 */
/* ================================================================================= */

/**
 * @brief 根据已注册任务的周期和相位编制监督计划。
 *
 * @param[in] limits 每个用户任务一项的硬限表，调用期间有效。
 * @param[in] count 表项数，等于用户任务数。
 * @param[out] plan 调用方清零的 FLYOS_IDLE_PRIORITY 个槽，失败时丢弃全部内容。
 * @return 启动前所有硬限通过校验时返回 true，阶段或配置错误时返回 false。
 */
bool flyos_task_read_limits(const flyos_limit_t *limits, size_t count, task_limit_t *plan);

/**
 * @brief 查询首轮释放是否已处理。
 *
 * @return 调度器已启动时返回 true，否则返回 false。
 */
bool flyos_kernel_started(void);

/* ================================================================================= */
/* 监督模块提供的状态查询 */
/* ================================================================================= */

/**
 * @brief 查询任务计划和监督策略是否已冻结。
 *
 * @return 冻结后返回 true，配置前返回 false。
 */
bool safety_configured(void);

/**
 * @brief 检查候选存储是否覆盖监督状态。
 *
 * @param[in] begin 候选范围的首地址。
 * @param[in] end 大于 begin 的结束地址，不含该字节。
 * @return 存储范围相交时返回 true，否则返回 false。
 */
bool safety_storage_overlaps(uintptr_t begin, uintptr_t end);

/* --------------------------------------------------------------------------------- */
/* 启动、节拍与任务交接 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 在首次释放前建立原始计数与逻辑时间的对应关系，装载监督中断。
 *
 * @param[in] epoch_us START SVC 采样的启动基准，单位为微秒。
 */
void start_supervision(uint64_t epoch_us);

/**
 * @brief 检查本次与上次节拍的间隔，发布比较中断可见的节拍进度。
 *
 * @param[in] now_us 本拍逻辑时间，单位为微秒。
 */
void publish_tick_time(uint64_t now_us);

/**
 * @brief 判断任务能否参加下一次批量释放。
 *
 * @param[in] priority 用户任务优先级，同时也是监督槽下标。
 * @param[in] next_release_us 调度器计划的下一次释放时刻，单位为微秒。
 * @return 监督计划与调度计划一致时返回 true，否则返回 false。
 */
bool safety_release_matches(uint32_t priority, uint64_t next_release_us);

/**
 * @brief 将已预检的到期任务一次登记为待完成。
 *
 * @param[in] due_mask 每个置位对应一个到期优先级，零表示没有任务到期。
 */
void safety_accept_batch(uint32_t due_mask);

/**
 * @brief 逐项扫描时接纳一个实例，重复释放或跳过计划点会触发故障。
 *
 * @param[in] slot 对应用户任务的优先级。
 * @param[in] scheduled_us 本轮计划释放的逻辑时间，单位为微秒。
 * @param[in] missed 上轮未完成或已错过完整周期时为 true。
 */
void accept_task_release(uint32_t slot, uint64_t scheduled_us, bool missed);

/**
 * @brief 结算上一段驻留时间，为下一任务装载剩余预算。
 *
 * @param[in] priority 下一任务的优先级。切换到 idle 时只结算上一段。
 */
void budget_switch_to(uint32_t priority);

/**
 * @brief 检查活动实例和硬限，成功后推进监督期限。
 *
 * @param[in] slot 正在提交完成的用户任务优先级。
 * @param[in] now_us 本次完成的逻辑时间，单位为微秒。
 */
void commit_task_completion(uint32_t slot, uint64_t now_us);

#else

/* --------------------------------------------------------------------------------- */
/* 关闭监督时的内联实现 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 通用构型由调度器独立建立启动基准。
 *
 * @param[in] epoch_us 调度器的启动时间，单位为微秒。
 */
static inline void start_supervision(uint64_t epoch_us)
{
    (void)epoch_us;
}

/**
 * @brief 通用构型仅由调度器记录节拍。
 *
 * @param[in] now_us 当前节拍的逻辑时间，单位为微秒。
 */
static inline void publish_tick_time(uint64_t now_us)
{
    (void)now_us;
}

/**
 * @brief 通用构型以调度器的周期表为准。
 *
 * @param[in] priority 用户任务优先级。
 * @param[in] next_release_us 下一次计划释放的逻辑时间，单位为微秒。
 * @return 始终返回 true，允许使用批量释放。
 */
static inline bool safety_release_matches(uint32_t priority, uint64_t next_release_us)
{
    (void)priority;
    (void)next_release_us;
    return true;
}

/**
 * @brief 通用构型以就绪位图记录释放。
 *
 * @param[in] due_mask 本拍到期的任务位图。
 */
static inline void safety_accept_batch(uint32_t due_mask)
{
    (void)due_mask;
}

/**
 * @brief 通用构型跳过驻留预算交接。
 *
 * @param[in] priority 下一任务的优先级，允许 idle。
 */
static inline void budget_switch_to(uint32_t priority)
{
    (void)priority;
}

/**
 * @brief 通用构型由调度器记录完成次数。
 *
 * @param[in] slot 提交完成的用户任务优先级。
 * @param[in] now_us 本次完成的逻辑时间，单位为微秒。
 */
static inline void commit_task_completion(uint32_t slot, uint64_t now_us)
{
    (void)slot;
    (void)now_us;
}
#endif /* FLYOS_SAFETY_ENABLE */

#endif /* FLYOS_SAFETY_H */
