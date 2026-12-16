/**
 * @file flyos.h
 * @brief 静态周期任务、固定优先级抢占与截止期诊断。
 */
#ifndef FLYOS_H
#define FLYOS_H

/* C 与汇编共用的编译配置。 */
/*===========================================================================
 * 编译配置与参数校验
 *===========================================================================*/

#ifdef FLYOS_CONFIG_HEADER
#include FLYOS_CONFIG_HEADER
#endif

#define FLYOS_MAX_TASKS          8
#define FLYOS_IDLE_PRIORITY      7
#define FLYOS_STACK_ALIGNMENT    8
#define FLYOS_MIN_STACK_SIZE     256
#define FLYOS_MAX_MEMORY_RANGES  12

#ifndef FLYOS_MAX_DOMAINS
#define FLYOS_MAX_DOMAINS        7
#endif
#ifndef FLYOS_MAX_DOMAIN_ENTRIES
#define FLYOS_MAX_DOMAIN_ENTRIES 8
#endif
#ifndef FLYOS_MAX_DOMAIN_REGIONS
#define FLYOS_MAX_DOMAIN_REGIONS 4
#endif
#ifndef FLYOS_IDLE_STACK_SIZE
#define FLYOS_IDLE_STACK_SIZE 512
#endif
#ifndef FLYOS_TICK_RATE_HZ
#define FLYOS_TICK_RATE_HZ 1000
#endif
#ifndef FLYOS_FPU_ENABLE
#define FLYOS_FPU_ENABLE 1
#endif
#if FLYOS_FPU_ENABLE != 0 && FLYOS_FPU_ENABLE != 1
#error "FLYOS_FPU_ENABLE must be 0 or 1"
#endif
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
#if FLYOS_IDLE_STACK_SIZE < FLYOS_MIN_STACK_SIZE || FLYOS_IDLE_STACK_SIZE % FLYOS_STACK_ALIGNMENT != 0
#error "Invalid idle stack size"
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

/*===========================================================================
 * 基础类型与返回值
 *===========================================================================*/

typedef uint32_t flyos_tick_t; /* 以配置频率递增并按模2^32回绕的绝对tick或时长。 */

typedef enum {
    FLYOS_OK      = 0,  /* 操作成功。 */
    FLYOS_INVALID = -1, /* 参数、句柄、优先级或存储范围不合法。 */
    FLYOS_STATE   = -2, /* 生命周期或调用上下文不允许。 */
    FLYOS_TIMEOUT = -3  /* 受限域调用在接纳前已经到期。 */
} flyos_status_t;       /* 接口返回值。 */

typedef struct flyos_task flyos_task_t;         /* 任务句柄。 */
typedef struct flyos_domain flyos_domain_t;     /* 受限域句柄。 */
typedef void (*flyos_task_proc_t)(void *param); /* 任务入口；param为创建时借用的永久上下文。 */
typedef void (*flyos_domain_proc_t)(void);      /* 无参数受限入口，不得访问域外可写数据。 */

/*===========================================================================
 * 故障与平台回调类型
 *===========================================================================*/

typedef enum {
    FLYOS_FAULT_CONTEXT, /* 非法调用或异常来源。 */
    FLYOS_FAULT_FRAME,   /* 异常现场或栈损坏。 */
    FLYOS_FAULT_DOMAIN,  /* 域身份、阶段、入口或映射违规。 */
    FLYOS_FAULT_TIMEOUT, /* 已接纳的绝对截止失效。 */
    FLYOS_FAULT_MPU,     /* 保护底图或运行槽失效。 */
    FLYOS_FAULT_CLOCK    /* 单调时钟倒退或绝对计划超出64位范围。 */
} flyos_fault_reason_t;  /* 内核故障类型。 */

typedef uint64_t (*flyos_now_us_t)(void);                   /* ISR安全、单调、不阻塞且不使用FP的直接微秒时钟。 */
typedef void     (*flyos_fault_t)(flyos_fault_reason_t);    /* ISR安全、不阻塞、不使用FP；返回时内核仍永久停止。 */
typedef bool     (*flyos_protection_ready_t)(void);         /* 检查静态底图、向量封存及始终可达的故障路径。 */

/*===========================================================================
 * 内存保护配置类型
 *===========================================================================*/

typedef struct {
    uintptr_t begin;    /* 闭区间起点。 */
    uintptr_t end;      /* 开区间终点，不得回绕。 */
} flyos_memory_range_t; /* 内存地址范围。 */

typedef enum {
    FLYOS_REGION_READ_ONLY  = 1, /* 特权及非特权只读。 */
    FLYOS_REGION_READ_WRITE = 2  /* 特权及非特权读写，必须XN。 */
} flyos_region_access_t;         /* 域窗口访问权限。 */

typedef struct {
    uintptr_t             base;              /* 按区域大小对齐的 MPU 基址。 */
    size_t                size;              /* 至少32字节的2次幂；32位地址空间内。 */
    flyos_region_access_t access;            /* 只允许公开的受限权限。 */
    bool                  execute;           /* 仅只读窗口可执行。 */
    uint8_t               subregion_disable; /* 256字节以下必须为0，不允许全部关闭。 */
} flyos_region_config_t;                     /* MPU 区域配置。 */

typedef struct {
    uint8_t                     expected_regions;    /* 必须等于硬件MPU->TYPE区域数及所选平台能力。 */
    uint8_t                     domain_region_first; /* 端口独占连续运行窗口的首槽。 */
    uint8_t                     domain_region_count; /* 单域预算，1..FLYOS_MAX_DOMAIN_REGIONS。 */
    uint8_t                     stack_guard_region;  /* 最高优先级 guard 槽，须位于域窗口槽外。 */
    flyos_memory_range_t        msp_stack;           /* 始终可访问的异常栈范围。 */
    const flyos_memory_range_t *executable;          /* SVC来源及冻结入口允许的代码范围。 */
    size_t                      executable_count;    /* 范围数量，1..FLYOS_MAX_MEMORY_RANGES。 */
    const flyos_memory_range_t *allowed;             /* 域可映射范围，包含独立域栈及其guard。 */
    size_t                      allowed_count;       /* 0..FLYOS_MAX_MEMORY_RANGES；0表示不接纳任何域。 */
    const flyos_memory_range_t *forbidden;           /* 内核、父任务栈、向量及其他禁止的范围。 */
    size_t                      forbidden_count;     /* 范围数量，1..FLYOS_MAX_MEMORY_RANGES。 */
    flyos_protection_ready_t    ready;               /* start 阶段检查静态底图。 */
} flyos_protection_config_t;                         /* MPU 保护配置。 */

/*===========================================================================
 * 内核与周期任务配置
 *===========================================================================*/

typedef struct {
    void                            *idle_stack_buffer; /* 永久独占的 idle 栈。 */
    size_t                           idle_stack_size;   /* 至少FLYOS_MIN_STACK_SIZE且8字节对齐。 */
    void                            *idle_guard_buffer; /* 紧贴可用栈之前的MPU guard；基础模式可为空。 */
    size_t                           idle_guard_size;   /* 保护模式为合法MPU区域大小。 */
    const flyos_protection_config_t *protection;        /* 空为基础模式；非空要求芯片MPU能力与静态底图。 */
    flyos_now_us_t                   now_us;            /* 必需，微秒单调时钟；周期释放不依赖tick中断次数。 */
    flyos_fault_t                    fault;             /* 可为空；保护模式必需。 */
} flyos_kernel_config_t;                                /* 内核初始化配置。 */

typedef struct {
    const char       *name;           /* 借用至复位的非空任务名称。 */
    flyos_task_proc_t proc;           /* 不得返回的非空入口。 */
    void             *param;          /* 传给入口的永久上下文；允许为空。 */
    void             *stack_buffer;   /* 永久独占栈，8 字节对齐。 */
    size_t            stack_size;     /* 栈字节数；8的倍数且至少FLYOS_MIN_STACK_SIZE。 */
    uint8_t           priority;       /* 0最高、6最低用户优先级；7由idle保留，不允许重复。 */
    void             *guard_buffer;   /* 前置 guard，保护模式必需。 */
    size_t            guard_size;     /* 合法MPU区域大小；基础模式可为0。 */
    flyos_tick_t      period_ticks;   /* 周期，1..FLYOS_MAX_PERIOD_TICKS；启动后冻结。 */
    flyos_tick_t      phase_ticks;    /* 相对内核启动基准的首轮相位，必须小于周期。 */
    flyos_tick_t      deadline_ticks; /* 相对每轮计划释放的截止，1..period_ticks。 */
} flyos_task_config_t;                /* 任务配置，创建时复制。 */

/*===========================================================================
 * 任务诊断类型
 *===========================================================================*/

typedef struct {
    uint64_t release_us;      /* 最近一次接纳的计划释放时刻，绝对微秒。 */
    uint64_t next_release_us; /* 最早尚未结算的计划释放点，绝对微秒。 */
    bool     active;          /* 本轮已释放且尚未提交完成。 */
} flyos_task_period_t;        /* 周期实例快照。 */

typedef struct {
    uint64_t release_us;         /* 最近一次接纳的计划释放时刻，统一绝对微秒时基。 */
    uint64_t deadline_us;        /* 本轮绝对截止；在截止时刻完成视为按时。 */
    uint64_t max_start_delay_us; /* 从计划释放到本轮首次获得调度的最大延迟。 */
    uint32_t release_count;      /* 已接纳实例数量；所有计数在UINT32_MAX饱和。 */
    uint32_t completion_count;   /* 已报告完成的实例数量。 */
    uint32_t deadline_misses;    /* 超过截止且未完成的实例数量；每个实例最多记一次。 */
    uint32_t missed_releases;    /* 因上一轮未完成或检查迟到而跳过的释放数量。 */
} flyos_task_timing_t;           /* 周期任务运行统计。 */

typedef struct {
    const char         *name;                   /* 借用的永久任务名，只读。 */
    uintptr_t           stack_begin;            /* 完整栈起点。 */
    size_t              stack_size;             /* 完整栈字节数。 */
    uintptr_t           saved_sp;               /* 父任务保存的 SP。 */
    size_t              stack_high_water_bytes; /* 按填充值估算的栈使用量，字节。 */
    uint8_t             priority;               /* 固定优先级。 */
    bool                ready;                  /* 快照时处于可调度状态。 */
    bool                domain_active;          /* 快照时owner的域已ACTIVE，含被抢占。 */
    bool                guard_intact;           /* 采样时父任务栈首尾的两个保护字均完整。 */
    flyos_task_timing_t timing;                 /* 周期时间诊断；idle全部为0。 */
} flyos_task_info_t;                            /* 任务诊断快照。 */

/*===========================================================================
 * 受限域配置类型
 *===========================================================================*/

typedef struct {
    uint32_t            entry_id; /* 域内唯一的调用标识，不要求连续。 */
    flyos_domain_proc_t proc;     /* 非空、合法可执行区域内的Thumb入口。 */
} flyos_domain_entry_t;           /* 域入口，绑定时复制。 */

typedef struct {
    void                        *stack_buffer; /* 独立永久栈，不与任何父栈重叠。 */
    size_t                       stack_size;   /* 至少256字节且8字节对齐。 */
    void                        *guard_buffer; /* 紧贴栈之前、对齐的不可访问MPU区域。 */
    size_t                       guard_size;   /* 至少32字节的2次幂。 */
    const flyos_domain_entry_t  *entries;      /* 1..FLYOS_MAX_DOMAIN_ENTRIES，bind复制。 */
    size_t                       entry_count;  /* 入口数量。 */
    const flyos_region_config_t *regions;      /* 域所需完整受限窗口，必须包含栈。 */
    size_t                       region_count; /* 1..domain_region_count。 */
} flyos_domain_config_t;                       /* 每个任务最多绑定一个域。 */

/*===========================================================================
 * 内核初始化与启动接口
 *===========================================================================*/

/**
 * @brief 从未屏蔽的特权线程初始化一次内核。
 *
 * @param[in] config 描述调用期间借用；idle 栈/guard 永久独占，now_us 必需。
 * @return true 成功；false 为配置或状态错误。
 */
bool flyos_kernel_init(const flyos_kernel_config_t *config);

/**
 * @brief 从未屏蔽的特权线程启动调度。
 *
 * @return 条件不满足返回 false；真实 Cortex-M 成功不返回。
 */
bool flyos_kernel_start(void);

/*===========================================================================
 * 任务管理接口
 *===========================================================================*/

/**
 * @brief 启动前创建唯一优先级的永久任务。
 *
 * @param[in] config 描述被复制；栈、名称及参数资源有效到复位。
 * @return 成功为句柄，失败为 NULL；失败不发布任务槽。
 */
flyos_task_t *flyos_task_create(const flyos_task_config_t *config);

/**
 * @brief 读取当前任务身份。
 *
 * @return 启动前为 NULL；合法 ISR 中为被中断任务。
 */
flyos_task_t *flyos_task_current(void);

/*===========================================================================
 * 周期任务与时间接口
 *===========================================================================*/

/**
 * @brief 提交本轮完成并等待下一次周期释放。
 *
 * @return OK 成功；STATE 为调用上下文不允许。
 * @note 首轮由内核释放；普通超期只计数，完成时已到释放点跳过。
 */
flyos_status_t flyos_task_wait_period(void);

/**
 * @brief 读取启动后的 tick 数，按模 2^32 回绕。
 *
 * @return 启动前为 0；仅特权线程或合法 ISR 可调用。
 */
flyos_tick_t flyos_kernel_get_ticks(void);

/*===========================================================================
 * 任务诊断接口
 *===========================================================================*/

/**
 * @brief 读取最近已发布的周期实例及下一计划释放点。
 * @param[in] task 已创建且至少释放过一次的周期任务句柄。
 * @param[out] out 非空输出，失败时保持原值。
 * @return 特权线程成功读取返回 true。
 * @note 在同一临界区采样释放时刻、下一释放点及活动状态，只读任务元数据。
 */
bool flyos_task_get_period(const flyos_task_t *task, flyos_task_period_t *out);

/**
 * @brief 读取周期任务的时间统计，不访问任务栈，也不推进释放或计数。
 * @note 尚未首次释放的周期任务返回全零统计，等待态返回最近的累计值。
 *
 * @param[in] task 已创建的非空闲周期任务句柄。
 * @param[out] out 非空统计副本，失败保持原值。
 * @return 启动后特权线程读取成功返回 true，参数、阶段或调用上下文无效返回 false。
 */
bool flyos_task_get_timing(const flyos_task_t *task, flyos_task_timing_t *out);

/**
 * @brief 复制诊断副本，锁外估算栈水位。
 *
 * @param[in] task 已创建的任务句柄。
 * @param[out] out 非空；失败保持原值。
 * @return true 成功；false 为参数或调用上下文拒绝。
 */
bool flyos_task_get_info(const flyos_task_t *task, flyos_task_info_t *out);

/*===========================================================================
 * 受限域调用接口
 *===========================================================================*/

/**
 * @brief 启动后由当前可信 owner 冻结域配置，不允许嵌套绑定。
 *
 * @param[in] config 描述及表被复制；栈、guard 与映射存储永久有效。
 * @param[out] out 非空；仅成功写入域句柄。
 * @return OK 成功；INVALID 描述错误；STATE 为上下文或容量拒绝。
 */
flyos_status_t flyos_domain_bind(const flyos_domain_config_t *config, flyos_domain_t **out);

/**
 * @brief 由绑定 owner 执行冻结入口。
 *
 * @param[in] domain 已绑定域；非法身份、入口或重入为保护故障。
 * @param[in] entry_id 冻结入口标识。
 * @param[in] deadline_us 单调微秒时基的绝对截止。
 * @return 接纳前过期为 TIMEOUT，完成为 OK；保护故障不返回。
 * @note 接纳后直至可信父线程提交完成，检查点发现到期即进入保护故障。
 */
flyos_status_t flyos_domain_call(flyos_domain_t *domain, uint32_t entry_id, uint64_t deadline_us);

#endif

#endif
