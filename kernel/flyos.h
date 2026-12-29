/**
 * @file flyos.h
 * @brief flyos 静态周期任务、受限域和可选的时限监督。
 *
 * 初始化后创建周期任务。启用监督时，最后一次创建与启动之间必须设置全部任务的硬限。
 * 任务按静态优先级调度，调用 flyos_task_wait_period() 提交本轮完成并等待下一次释放。
 */
#ifndef FLYOS_H
#define FLYOS_H

/* ================================================================================= */
/* 编译配置与参数校验 */
/* ================================================================================= */

#ifdef FLYOS_CONFIG_HEADER
#include FLYOS_CONFIG_HEADER
#endif

/* 配置头与 CMake 选择的源文件必须使用同一监督构型，汇编入口也参与校验。 */
#if defined(FLYOS_BUILD_SAFETY) && (!defined(FLYOS_SAFETY_ENABLE) || FLYOS_SAFETY_ENABLE != FLYOS_BUILD_SAFETY)
#error "FLYOS_SAFETY_ENABLE conflicts with the flyos build"
#endif

/* 在默认值补入前核对 ABI，配置头取消开关也须拒绝。 */
#if defined(FLYOS_BUILD_FPU) && (!defined(FLYOS_FPU_ENABLE) || FLYOS_FPU_ENABLE != FLYOS_BUILD_FPU)
#error "FLYOS_FPU_ENABLE conflicts with the flyos build"
#endif

/* --------------------------------------------------------------------------------- */
/* 任务池、域容量与节拍频率 */
/* --------------------------------------------------------------------------------- */

#define FLYOS_MAX_TASKS         8
#define FLYOS_IDLE_PRIORITY     7
#define FLYOS_STACK_ALIGNMENT   8
#define FLYOS_MIN_STACK_SIZE    256
#define FLYOS_MAX_MEMORY_RANGES 12

#ifndef FLYOS_MAX_DOMAINS
#define FLYOS_MAX_DOMAINS 7
#endif

#ifndef FLYOS_MAX_DOMAIN_ENTRIES
#define FLYOS_MAX_DOMAIN_ENTRIES 8
#endif

#ifndef FLYOS_MAX_DOMAIN_REGIONS
#define FLYOS_MAX_DOMAIN_REGIONS 4
#endif

#ifndef FLYOS_TICK_RATE_HZ
#define FLYOS_TICK_RATE_HZ 1000
#endif
/* --------------------------------------------------------------------------------- */
/* 浮点现场与时限监督 */
/* --------------------------------------------------------------------------------- */

#ifndef FLYOS_FPU_ENABLE
#define FLYOS_FPU_ENABLE 1
#endif

#if FLYOS_FPU_ENABLE != 0 && FLYOS_FPU_ENABLE != 1
#error "FLYOS_FPU_ENABLE must be 0 or 1"
#endif

/* 启用监督时，每个调度节拍对应一次参考时钟事件。 */
#ifndef FLYOS_SAFETY_ENABLE
#define FLYOS_SAFETY_ENABLE 0
#endif

#if FLYOS_SAFETY_ENABLE
#ifndef FLYOS_REFERENCE_HZ
#define FLYOS_REFERENCE_HZ 32000U
#endif

#ifndef FLYOS_REFERENCE_INTERVALS
#define FLYOS_REFERENCE_INTERVALS 32U
#endif

#ifndef FLYOS_REFERENCE_MARGIN_US
#define FLYOS_REFERENCE_MARGIN_US 120U
#endif

#ifndef FLYOS_COMPARE_INTERVAL_US
#define FLYOS_COMPARE_INTERVAL_US 200U
#endif

#ifndef FLYOS_RECOVERY_RESERVE_US
#define FLYOS_RECOVERY_RESERVE_US 600U
#endif

#if FLYOS_REFERENCE_HZ < 2000U || FLYOS_REFERENCE_HZ > 900000U
#error "Invalid supervision reference frequency"
#endif

#define FLYOS_REFERENCE_TICKS ((FLYOS_REFERENCE_HZ + FLYOS_TICK_RATE_HZ / 2U) / FLYOS_TICK_RATE_HZ)
#endif

/* 可选的确定性配置，默认按需保存浮点现场，SysTick 与 PendSV 同优先级。 */
#ifndef FLYOS_FIXED_FP_FRAME
#define FLYOS_FIXED_FP_FRAME 0
#endif

#ifndef FLYOS_TICK_AT_SYSCALL_PRIORITY
#define FLYOS_TICK_AT_SYSCALL_PRIORITY 0
#endif

#if FLYOS_FIXED_FP_FRAME && !FLYOS_FPU_ENABLE
#error "Fixed FP frames require FPU support"
#endif

#ifndef FLYOS_EAGER_FP
#define FLYOS_EAGER_FP 0
#endif

#if FLYOS_SAFETY_ENABLE != 0 && FLYOS_SAFETY_ENABLE != 1
#error "FLYOS_SAFETY_ENABLE must be 0 or 1"
#endif

#if FLYOS_EAGER_FP != 0 && FLYOS_EAGER_FP != 1
#error "FLYOS_EAGER_FP must be 0 or 1"
#endif

#if FLYOS_EAGER_FP && !FLYOS_SAFETY_ENABLE
#error "Eager FP comparison requires supervision"
#endif

/* --------------------------------------------------------------------------------- */
/* 中断优先级与配置约束 */
/* --------------------------------------------------------------------------------- */

#ifndef FLYOS_PORT_NVIC_PRIORITY_BITS
#define FLYOS_PORT_NVIC_PRIORITY_BITS 4
#endif

#ifndef FLYOS_PORT_PRIORITY_GROUPING
#define FLYOS_PORT_PRIORITY_GROUPING 0
#endif

#ifndef FLYOS_MAX_SYSCALL_PRIORITY
#define FLYOS_MAX_SYSCALL_PRIORITY 0x80
#endif

#if FLYOS_MAX_DOMAINS < 1 || FLYOS_MAX_DOMAINS >= FLYOS_MAX_TASKS
#error "Invalid domain pool capacity"
#endif

#if FLYOS_MAX_DOMAIN_ENTRIES < 1 || FLYOS_MAX_DOMAIN_REGIONS < 1
#error "A domain must have room for at least one entry and one region"
#endif

#if FLYOS_PORT_NVIC_PRIORITY_BITS < 1 || FLYOS_PORT_NVIC_PRIORITY_BITS > 7
#error "Invalid NVIC priority width"
#endif

#if FLYOS_PORT_PRIORITY_GROUPING < 0 || FLYOS_PORT_PRIORITY_GROUPING > (7 - FLYOS_PORT_NVIC_PRIORITY_BITS)
#error "All priority bits must be preemption bits"
#endif

#if FLYOS_MAX_SYSCALL_PRIORITY <= 0 || FLYOS_MAX_SYSCALL_PRIORITY > 255
#error "Invalid BASEPRI threshold"
#endif

#if (FLYOS_MAX_SYSCALL_PRIORITY & ((1 << (8 - FLYOS_PORT_NVIC_PRIORITY_BITS)) - 1)) != 0
#error "BASEPRI uses unimplemented priority bits"
#endif

#if FLYOS_TICK_RATE_HZ < 1 || FLYOS_TICK_RATE_HZ > 10000
#error "Invalid tick rate"
#endif

#if 1000000 % FLYOS_TICK_RATE_HZ != 0
#error "Tick period must be an integer number of microseconds"
#endif

#ifndef __ASSEMBLER__
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FLYOS_MAX_PERIOD_TICKS INT32_MAX
#define FLYOS_TICK_US          (1000000U / FLYOS_TICK_RATE_HZ)

/* ================================================================================= */
/* 基础类型与返回值 */
/* ================================================================================= */

/* 按配置频率递增、以 2^32 为模回绕的节拍或时长。 */
typedef uint32_t flyos_tick_t;

/* 调用方能处理的状态，致命故障由端口单独处理。 */
typedef enum {
    FLYOS_OK      = 0,  /* 操作成功。 */
    FLYOS_INVALID = -1, /* 参数、句柄、优先级或存储范围不合法。 */
    FLYOS_STATE   = -2, /* 生命周期或调用上下文不允许。 */
    FLYOS_TIMEOUT = -3  /* 调用未获得足够时间或可丢弃域已到期。 */
} flyos_status_t;

/* --------------------------------------------------------------------------------- */
/* 故障与平台回调 */
/* --------------------------------------------------------------------------------- */

/* 内核故障类型。 */
typedef enum {
    FLYOS_FAULT_CONTEXT, /* 非法调用或异常来源。 */
    FLYOS_FAULT_FRAME,   /* 异常现场或栈损坏。 */
    FLYOS_FAULT_DOMAIN,  /* 域身份、阶段、入口或映射违规。 */
    FLYOS_FAULT_TIMEOUT, /* 已接纳的绝对截止失效。 */
    FLYOS_FAULT_MPU,     /* 保护底图或运行槽失效。 */
    FLYOS_FAULT_CLOCK    /* 单调时钟倒退或绝对计划超出 64 位范围。 */
} flyos_fault_reason_t;

/* ISR 安全、单调、不阻塞且不使用浮点指令的微秒时钟。 */
typedef uint64_t (*flyos_now_us_t)(void);

/* 故障回调可能在异常中执行，须避免阻塞和浮点指令。回调返回后端口停机。 */
typedef void (*flyos_fault_t)(flyos_fault_reason_t reason);

/* 检查静态底图、向量封存及始终可达的故障路径。 */
typedef bool (*flyos_protection_ready_t)(void);

/* --------------------------------------------------------------------------------- */
/* 内存保护与内核配置 */
/* --------------------------------------------------------------------------------- */

/* MPU 映射使用半开区间 [begin, end)，相邻区间可以共用边界。 */
typedef struct {
    uintptr_t begin; /* 闭区间起点。 */
    uintptr_t end;   /* 开区间终点，不得回绕。 */
} flyos_memory_range_t;

/* 域窗口访问权限。 */
typedef enum {
    FLYOS_REGION_READ_ONLY  = 1, /* 特权及非特权只读。 */
    FLYOS_REGION_READ_WRITE = 2  /* 特权及非特权读写，必须禁止执行。 */
} flyos_region_access_t;

/* MPU 区域配置。 */
typedef struct {
    uintptr_t             base;              /* 按区域大小对齐的 MPU 基址。 */
    size_t                size;              /* 至少 32 字节的 2 次幂，32 位地址空间内。 */
    flyos_region_access_t access;            /* 只允许公开的受限权限。 */
    bool                  execute;           /* 仅只读窗口可执行。 */
    uint8_t               subregion_disable; /* 256 字节以下必须为 0，不允许全部关闭。 */
} flyos_region_config_t;

/* 启动时核对硬件槽位和异常栈。各范围表由端口按值复制。 */
typedef struct {
    uint8_t expected_regions;    /* 须与 MPU 硬件和所选平台的区域数一致。 */
    uint8_t domain_region_first; /* 端口独占连续运行窗口的首槽。 */
    uint8_t domain_region_count; /* 单域预算，1..FLYOS_MAX_DOMAIN_REGIONS。 */
    uint8_t stack_guard_region;  /* 最高优先级保护槽，须位于域窗口槽外。 */

    flyos_memory_range_t msp_stack; /* 始终可访问的异常栈范围。 */

    const flyos_memory_range_t *executable;       /* SVC 来源及冻结入口允许的代码范围。 */
    size_t                      executable_count; /* 范围数量，1..FLYOS_MAX_MEMORY_RANGES。 */
    const flyos_memory_range_t *allowed;          /* 允许映射的域栈、保护区及数据范围。 */
    size_t                      allowed_count;    /* 最多 FLYOS_MAX_MEMORY_RANGES 项，0 表示禁止域。 */
    const flyos_memory_range_t *forbidden;        /* 内核、父任务栈、向量及其他禁止的范围。 */
    size_t                      forbidden_count;  /* 范围数量，1..FLYOS_MAX_MEMORY_RANGES。 */

    flyos_protection_ready_t ready; /* 启动前核对静态映射和故障入口。 */
} flyos_protection_config_t;

/* 内核复制配置，idle 栈和保护区由调用方提供并保留到复位。 */
typedef struct {
    void  *idle_stack_buffer; /* 空闲任务的永久独占栈。 */
    size_t idle_stack_size;   /* 至少 FLYOS_MIN_STACK_SIZE 字节，按 8 字节对齐。 */
    void  *idle_guard_buffer; /* 栈前的 MPU 保护区，基础模式可为空。 */
    size_t idle_guard_size;   /* 保护模式下须满足 MPU 区域大小要求。 */

    const flyos_protection_config_t *protection; /* 空指针选择基础模式，否则须提供静态 MPU 底图。 */

    flyos_now_us_t now_us; /* 必需的单调微秒时钟，周期释放以该时钟为准。 */
    flyos_fault_t  fault;  /* 通用 MPU 模式必需，监督目标走板级故障出口。 */
} flyos_kernel_config_t;

/* --------------------------------------------------------------------------------- */
/* 周期任务与诊断快照 */
/* --------------------------------------------------------------------------------- */

/* 任务句柄由内核持有，调用方只借用指针。 */
typedef struct flyos_task flyos_task_t;

/* 任务入口。param 为创建时借用的永久上下文。 */
typedef void (*flyos_task_proc_t)(void *param);

/* 创建时复制描述。栈、名称和入口参数须在任务整个生命周期内有效。 */
typedef struct {
    const char       *name;  /* 借用至复位的非空任务名称。 */
    flyos_task_proc_t proc;  /* 不得返回的非空入口。 */
    void             *param; /* 传给入口的永久上下文，允许为空。 */

    void   *stack_buffer; /* 永久独占栈，8 字节对齐。 */
    size_t  stack_size;   /* 至少 FLYOS_MIN_STACK_SIZE 字节，大小为 8 的倍数。 */
    uint8_t priority;     /* 0 最高，6 最低，7 留给空闲任务，优先级不可重复。 */

    void  *guard_buffer; /* 栈前保护区，保护模式必需。 */
    size_t guard_size;   /* 合法的 MPU 区域大小，基础模式可为 0。 */

    flyos_tick_t period_ticks;   /* 周期，1 至 FLYOS_MAX_PERIOD_TICKS，启动后冻结。 */
    flyos_tick_t phase_ticks;    /* 相对内核启动基准的首轮相位，必须小于周期。 */
    flyos_tick_t deadline_ticks; /* 相对每轮计划释放的截止，1 至 period_ticks。 */
} flyos_task_config_t;

/* 周期实例快照。 */
typedef struct {
    uint64_t release_us;      /* 最近一次接纳的计划释放时刻，绝对微秒。 */
    uint64_t next_release_us; /* 最早尚未结算的计划释放点，绝对微秒。 */
    bool     active;          /* 本轮已释放且尚未提交完成。 */
} flyos_task_period_t;

/* 周期任务运行统计。 */
typedef struct {
    uint64_t release_us;         /* 最近一次接纳的计划释放时刻，统一绝对微秒时基。 */
    uint64_t deadline_us;        /* 本轮绝对截止，在截止时刻完成视为按时。 */
    uint64_t max_start_delay_us; /* 从计划释放到本轮首次获得调度的最大延迟。 */
    uint32_t release_count;      /* 已接纳实例数量，所有计数在 UINT32_MAX 饱和。 */
    uint32_t completion_count;   /* 已报告完成的实例数量。 */
    uint32_t deadline_misses;    /* 超过截止且未完成的实例数量，每个实例最多记一次。 */
    uint32_t missed_releases;    /* 因上一轮未完成或检查迟到而跳过的释放数量。 */
} flyos_task_timing_t;

/* 任务诊断快照。 */
typedef struct {
    const char         *name;                   /* 借用的永久任务名，只读。 */
    uintptr_t           stack_begin;            /* 完整栈起点。 */
    size_t              stack_size;             /* 完整栈字节数。 */
    uintptr_t           saved_sp;               /* 父任务保存的 SP。 */
    size_t              stack_high_water_bytes; /* 按填充值估算的栈使用量，字节。 */
    uint8_t             priority;               /* 固定优先级。 */
    bool                ready;                  /* 快照时处于可调度状态。 */
    bool                domain_active;          /* 所属域处于活动阶段，包括被抢占期间。 */
    bool                guard_intact;           /* 采样时父任务栈首尾的两个保护字均完整。 */
    flyos_task_timing_t timing;                 /* 周期诊断，空闲任务各项均为 0。 */
} flyos_task_info_t;

/* --------------------------------------------------------------------------------- */
/* 受限域与入口表 */
/* --------------------------------------------------------------------------------- */

/* 受限域句柄在绑定成功后有效。 */
typedef struct flyos_domain flyos_domain_t;

/* 无参数受限入口，不得访问域外可写数据。 */
typedef void (*flyos_domain_proc_t)(void);

/* 域入口，绑定时复制。 */
typedef struct {
    uint32_t            entry_id; /* 域内唯一的调用标识，不要求连续。 */
    flyos_domain_proc_t proc;     /* 非空、合法可执行区域内的 Thumb 入口。 */
} flyos_domain_entry_t;

/* 每个任务最多绑定一个域。 */
typedef struct {
    void  *stack_buffer; /* 独立永久栈，不与任何父栈重叠。 */
    size_t stack_size;   /* 至少 256 字节且 8 字节对齐。 */
    void  *guard_buffer; /* 紧贴栈之前、对齐的不可访问 MPU 区域。 */
    size_t guard_size;   /* 至少 32 字节的 2 次幂。 */

    const flyos_domain_entry_t *entries;     /* 1 至 FLYOS_MAX_DOMAIN_ENTRIES 项，绑定时复制。 */
    size_t                      entry_count; /* 入口数量。 */

    const flyos_region_config_t *regions;      /* 域所需完整受限窗口，必须包含栈。 */
    size_t                       region_count; /* 1..domain_region_count。 */
} flyos_domain_config_t;

#if FLYOS_SAFETY_ENABLE

/* --------------------------------------------------------------------------------- */
/* 时限监督策略与健康快照 */
/* --------------------------------------------------------------------------------- */

/* 计划释放到可信完成的硬限，等于截止也按失败处理。 */
typedef struct {
    flyos_task_t *task;          /* 已注册的非空闲任务。 */
    uint32_t      hard_limit_us; /* 从计划释放到可信完成的开区间上限。 */
} flyos_limit_t;

/* 冻结后全体任务共用的监督窗口，单位为微秒。 */
typedef struct {
    uint32_t compare_us;       /* 快速比较间隔，50～250 µs。 */
    uint32_t poll_age_us;      /* 大于比较间隔，至多 500 µs。 */
    uint32_t tick_gap_us;      /* 大于一拍，至多 1800 µs。 */
    uint32_t reference_gap_us; /* 至少两拍，至多 2500 µs。 */
    uint32_t output_age_us;    /* 候选输出年龄上限，1～1000 µs。 */
    uint32_t recovery_us;      /* 域退出预留时间，须大于比较间隔且不超过监督周期上限。 */

    uint32_t budget_us[FLYOS_IDLE_PRIORITY]; /* 各槽每轮驻留上限，零表示仅检查墙钟硬限。 */
    uint32_t degraded_mask;                  /* 允许显式确认降级的非必需域，默认全禁。 */
} flyos_safety_policy_t;

/* 只读诊断副本，位图以任务优先级作为位号。 */
typedef struct {
    uint32_t configured;                            /* 有效任务优先级掩码。 */
    uint32_t pending;                               /* 已释放且未完成的优先级掩码。 */
    uint32_t quarantined;                           /* 本次启动中被隔离的受限域所属优先级。 */
    uint32_t completed[FLYOS_IDLE_PRIORITY];        /* 各优先级完成代号。 */
    uint32_t min_slack_us;                          /* 最小完成余量，无完成时为 UINT32_MAX。 */
    uint32_t polls;                                 /* 已完成的快速监督次数，允许模回绕。 */
    uint32_t last_output;                           /* 已消费的最新输出序号。 */
    uint32_t accepted;                              /* 已确认降级的隔离域，仍禁止再次进入。 */
    uint32_t max_residency_us[FLYOS_IDLE_PRIORITY]; /* 已启用预算的各槽累计驻留峰值。 */
} flyos_safety_health_t;
#endif /* FLYOS_SAFETY_ENABLE */

/* ================================================================================= */
/* 内核启动与系统时间 */
/* ================================================================================= */

/**
 * @brief 从未屏蔽的特权线程初始化一次内核。
 *
 * @param[in] config 描述调用期间借用，idle 栈/guard 永久独占，now_us 必需。
 * @return true 成功，false 为配置或状态错误。
 */
bool flyos_kernel_init(const flyos_kernel_config_t *config);

/**
 * @brief 从未屏蔽的特权线程启动调度。
 *
 * @return 条件不满足返回 false，真实 Cortex-M 成功不返回。
 */
bool flyos_kernel_start(void);

/**
 * @brief 读取启动后的 tick 数，按模 2^32 回绕。
 *
 * @return 自启动基准起经过的完整节拍数，启动前为 0。
 * @note 仅限特权线程或允许调用内核的中断。
 */
flyos_tick_t flyos_kernel_get_ticks(void);

/* --------------------------------------------------------------------------------- */
/* 周期任务 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 启动前创建唯一优先级的永久任务。
 *
 * @param[in] config 描述被复制，栈、名称及参数资源有效到复位。
 * @return 成功为句柄，失败为 NULL，失败不发布任务槽。
 */
flyos_task_t *flyos_task_create(const flyos_task_config_t *config);

/**
 * @brief 读取当前任务身份。
 *
 * @return 内核持有的当前任务句柄，启动前为 NULL。在允许调用内核的中断中返回被中断任务。
 */
flyos_task_t *flyos_task_current(void);

/**
 * @brief 提交本轮完成并等待下一次周期释放。
 *
 * @return 成功返回 FLYOS_OK，调用上下文不允许时返回 FLYOS_STATE。
 * @note 通用构型只统计超期并跳过重叠释放。受监督构型还会检查完成硬限与计划连续性。
 */
flyos_status_t flyos_task_wait_period(void);

/* --------------------------------------------------------------------------------- */
/* 任务诊断 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 读取最近已发布的周期实例及下一计划释放点。
 *
 * @param[in] task 已创建且至少释放过一次的周期任务句柄。
 * @param[out] out 非空输出，失败时保持原值。
 * @return 启动后特权线程读到有效实例返回 true，参数、上下文无效或尚未发布返回 false。
 * @note 任务已完成本轮时，快照仍保留本轮释放时刻，active 为 false。
 */
bool flyos_task_get_period(const flyos_task_t *task, flyos_task_period_t *out);

/**
 * @brief 读取周期任务统计。首次释放前各项为零，等待期间保留上一轮统计。
 *
 * @param[in] task 已创建的非空闲周期任务句柄。
 * @param[out] out 非空统计副本，失败保持原值。
 * @return 启动后特权线程读取成功返回 true，参数、阶段或调用上下文无效返回 false。
 */
bool flyos_task_get_timing(const flyos_task_t *task, flyos_task_timing_t *out);

/**
 * @brief 读取任务状态，栈水位按填充值估算，可能晚于其余字段的采样时刻。
 *
 * @param[in] task 已创建的任务句柄。
 * @param[out] out 非空，失败保持原值。
 * @return 初始化后特权线程取得已注册任务的快照时返回 true，否则返回 false。
 */
bool flyos_task_get_info(const flyos_task_t *task, flyos_task_info_t *out);

/* --------------------------------------------------------------------------------- */
/* 受限域调用 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 启动后由当前可信 owner 冻结域配置，不允许嵌套绑定。
 *
 * @param[in] config 描述及表被复制，栈、guard 与映射存储永久有效。
 * @param[out] out 非空，仅成功写入域句柄。
 * @return OK 成功，INVALID 描述错误，STATE 为上下文或容量拒绝。
 */
flyos_status_t flyos_domain_bind(const flyos_domain_config_t *config, flyos_domain_t **out);

/**
 * @brief 由绑定该域的父任务调用已登记的入口。
 *
 * @param[in] domain 已绑定域，非法身份、入口或重入为保护故障。
 * @param[in] entry_id 冻结入口标识。
 * @param[in] deadline_us 单调微秒时基的绝对截止。
 * @return 完成返回 FLYOS_OK，接纳前过期返回 FLYOS_TIMEOUT，受监督构型下域已封锁返回 FLYOS_STATE。
 * @note 保护故障不返回。接纳后直到可信父任务完成收尾，检查点发现到期即进入保护故障。
 */
flyos_status_t flyos_domain_call(flyos_domain_t *domain, uint32_t entry_id, uint64_t deadline_us);

#if FLYOS_SAFETY_ENABLE
/**
 * @brief 执行允许超时丢弃的非特权计算。
 *
 * @param[in] domain 当前任务绑定的域，只能有一个私有读写窗口，禁止共享锁及外设副作用。
 * @param[in] entry_id 绑定时冻结的入口标识，不允许嵌套调用。
 * @param[in] deadline_us 单调时钟上的绝对截止，须为父任务退出和收尾留出余量。
 * @retval FLYOS_OK 已按时返回并完成可信收尾。
 * @retval FLYOS_TIMEOUT 接纳前已过期、恢复余量不足，或建立可信父帧后超时并封锁了域。
 * @retval FLYOS_STATE 域已封锁或隔离调用的窗口数不符。
 * @note 接纳后至可信父现场建立并允许丢弃之前，超时会终止通道，调用不会返回。
 * @note 仅在成功且内容校验通过后提交结果。身份、时钟或现场损坏时终止通道。
 */
flyos_status_t flyos_domain_call_isolated(flyos_domain_t *domain, uint32_t entry_id, uint64_t deadline_us);

/* --------------------------------------------------------------------------------- */
/* 监督策略配置 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 返回适用于 1 kHz 台架的监督策略。
 *
 * @return 可独立修改的策略副本，修改副本不会影响内核。
 */
flyos_safety_policy_t flyos_safety_default_policy(void);

/**
 * @brief 在创建结束后一次性冻结全部用户任务的硬限与监督窗口。
 *
 * @param[in] limits 每个非空闲任务恰有一项，硬限须大于零且不超过任务相对截止。
 * @param[in] count 表项数，必须与创建的用户任务数相同。
 * @param[in] policy 非空策略，校验通过后按值复制。
 * @return 整表冻结成功返回 true，时机错误、重复配置或参数非法返回 false。
 * @note 监督任务周期上限为 INT32_MAX / 2 微秒，驻留预算不得超过硬限。
 * @note 只允许未屏蔽调度的特权线程在启动前调用。校验失败可修正后重试。
 */
bool flyos_safety_configure_policy(const flyos_limit_t *limits, size_t count, const flyos_safety_policy_t *policy);

/**
 * @brief 采用默认台架策略配置全部任务硬限。
 *
 * @param[in] limits 每个非空闲任务恰有一项，硬限须大于零且不超过任务相对截止。
 * @param[in] count 表项数，必须与创建的用户任务数相同。
 * @return 配置成功返回 true，参数、时机或调用环境不符合要求返回 false。
 */
bool flyos_safety_configure(const flyos_limit_t *limits, size_t count);

/* --------------------------------------------------------------------------------- */
/* 健康快照与降级许可 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 读取监督进度、完成余量和隔离状态。
 *
 * @param[out] out 非空快照缓冲区，失败时保持原值。
 * @return 启动后的特权线程读取成功返回 true，其他情况返回 false。
 * @note 快速比较计数可以独立推进，快照不能作为看门狗服务许可。
 */
bool flyos_safety_get_health(flyos_safety_health_t *out);

/**
 * @brief 可信管理线程在外部已批准降级后确认当前隔离集合。
 *
 * @param[in] mask 本次启动已隔离的全部任务位，须为非零且全部在启动策略允许范围内。
 * @return 首次确认当前集合时返回 true。重复、越权、未隔离或非线程调用返回 false。
 * @note 丢弃既往进度，不解除隔离。外部授权、备份结果及物理输出控制由集成方负责。
 */
bool flyos_safety_accept_isolation(uint32_t mask);

/**
 * @brief 在同一排他窗口检查并消费所有进度。
 *
 * @param[in] output_sequence 可信输出序号，须严格大于上次消费值。
 * @param[in] produced_at_us 生成输出时的原始微秒计数低字。
 * @return 通过时消费一次并返回 true，拒绝时保留进度并返回 false。
 * @note 先核对当前驻留预算。达到预算即触发 FLYOS_TRIP_BUDGET 并终止通道。
 * @note 调用方须屏蔽可修改监督状态的中断，直至完成服务或放弃本次许可。
 */
bool flyos_safety_take_lease(uint32_t output_sequence, uint32_t produced_at_us);
#endif /* FLYOS_SAFETY_ENABLE */

#endif /* __ASSEMBLER__ */

#endif /* FLYOS_H */
