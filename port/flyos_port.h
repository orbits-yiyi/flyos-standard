/**
 * @file flyos_port.h
 * @brief 内核与平台端口的私有接口。
 */
#ifndef FLYOS_PORT_H
#define FLYOS_PORT_H

#include "flyos.h"

/* 任务、调度和保护对象共用特权段。新增对象时同步核对存储冲突检查。 */
#define FLYOS_PRIVILEGED_DATA __attribute__((section(".bss.flyos_privileged")))

/* ================================================================================= */
/* 异常帧布局与平台常量 */
/* ================================================================================= */

/* 字节预算同时覆盖硬件基本/扩展帧、整数软件帧、S16-S31 和可选的 4 字节对齐补字。 */
#define FLYOS_FRAME_BASIC_BYTES       32U
#define FLYOS_FRAME_SOFTWARE_BYTES    36U
#define FLYOS_FRAME_EXTENDED_BYTES    104U
#define FLYOS_FRAME_FP_SOFTWARE_BYTES 64U
#define FLYOS_FRAME_MAX_BYTES         232U
#define FLYOS_FRAME_XPSR_THUMB        UINT32_C(0x01000000)
#define FLYOS_STACK_MAGIC_BOTTOM      UINT32_C(0xE25A2EA5)
#define FLYOS_STACK_MAGIC_TOP         UINT32_C(0xA52EA5E2)
#define FLYOS_STACK_FILL_BYTE         UINT8_C(0xA5)

/* CONTROL 中的特权与线程栈选择位，浮点状态位由异常返回路径维护。 */
#define FLYOS_CONTROL_NPRIV           UINT32_C(0x01)
#define FLYOS_CONTROL_SPSEL           UINT32_C(0x02)
#define FLYOS_CONTROL_THREAD_MASK     (FLYOS_CONTROL_NPRIV | FLYOS_CONTROL_SPSEL)

#ifndef FLYOS_PORT_MPU_REGIONS
#if defined(FLYOS_PLATFORM_S32K34X)
#define FLYOS_PORT_MPU_REGIONS 16
#elif defined(FLYOS_PLATFORM_STM32F4)
#define FLYOS_PORT_MPU_REGIONS 8
#else
#error "Select the S32K34x or STM32F4 port"
#endif
#endif

#if FLYOS_SAFETY_ENABLE
/* 原始计数模 2^32。限制最大前视量，使相位加硬限也不会跨越半空间。 */
#define FLYOS_MONITOR_MAX_PERIOD (INT32_MAX / 2U)
#endif /* FLYOS_SAFETY_ENABLE */

/* ================================================================================= */
/* 任务现场与故障类型 */
/* ================================================================================= */

/* 任务保存现场。 */
typedef struct {
    uintptr_t saved_sp;    /* R4 至 R11 和 EXC_RETURN 的软件现场起点。 */
    uintptr_t stack_begin; /* 排除底部保护字后的可用栈左边界。 */
    uintptr_t stack_end;   /* 排除顶部保护字后的可用栈右边界。 */

    uintptr_t       guard_base; /* 前置 MPU 保护区基址。 */
    size_t          guard_size; /* 前置 MPU 保护区字节数。 */
    flyos_domain_t *domain;     /* 绑定后固定，未绑定时为 NULL。 */
} flyos_context_t;

#if FLYOS_SAFETY_ENABLE
/* 首故障记录中的监督原因码。 */
enum {
    FLYOS_TRIP_DOMAIN = FLYOS_FAULT_TIMEOUT + 1U, /* 域到期、阶段不符或尚未收尾。 */
    FLYOS_TRIP_TASK   = 16U,                      /* 关键任务未在硬限前完成。 */
    FLYOS_TRIP_RELEASE,                           /* 计划点、实例或完成顺序不符。 */
    FLYOS_TRIP_CLOCK,                             /* 逻辑时钟和原始计数不符。 */
    FLYOS_TRIP_TICK,                              /* 调度节拍缺失。 */
    FLYOS_TRIP_COMPARE,                           /* 快速监督未执行或装载太迟。 */
    FLYOS_TRIP_REFERENCE,                         /* 参考时钟或进度不符。 */
    FLYOS_TRIP_SETUP,                             /* 监督未能启动。 */
    FLYOS_TRIP_CHECK,                             /* 试验自身判据失败。 */
    FLYOS_TRIP_BUDGET,                            /* 本轮累计驻留已经耗尽。 */
    FLYOS_MONITOR_SYSTEM = 255U                   /* 无特定任务。 */
};
#endif /* FLYOS_SAFETY_ENABLE */

/* ================================================================================= */
/* 端口启动与调度 */
/* ================================================================================= */

/**
 * @brief 配置异常优先级、栈对齐及 FPU。
 */
void flyos_port_init(void);

/**
 * @brief 平台初始化异常优先级前停止 SysTick。
 */
void flyos_port_stop_tick(void);

/**
 * @brief 提供启动时计算 SysTick 重载值所用的 CPU 频率。
 *
 * @return 当前频率，单位为 Hz。频率必须能被 FLYOS_TICK_RATE_HZ 整除。
 */
uint32_t flyos_port_get_cpu_clock_hz(void);

/**
 * @brief 校验启动现场、时钟及保护底图，成功后预装 SysTick 重载值。
 *
 * @return true 为重载值已预装，保护模式下底图已封存。
 */
bool flyos_port_start_ready(void);

/**
 * @brief 屏蔽调度异常、清除挂起并进入首任务汇编入口。
 *
 * @note 仅在 flyos_port_start_ready() 通过后调用，成功不返回。
 */
void flyos_port_start_scheduler(void);

/**
 * @brief START SVC 采样周期基准后清零计数并启动 SysTick。
 */
void flyos_port_start_tick(void);

/**
 * @brief 在空闲任务的特权线程上下文等待中断。
 */
void flyos_port_idle(void);

/* --------------------------------------------------------------------------------- */
/* 栈与保护配置 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 构造初始软件帧与硬件帧，保留保护字。
 *
 * @param[in,out] stack_buffer 非空、永久有效、8 字节对齐的独占栈。
 * @param[in] stack_size 栈字节数，至少 256 且 8 的倍数。
 * @param[in] entry 非空且不得返回的入口。
 * @param[in] param 传给入口的永久上下文，允许为空。
 * @return 初始软件 SP，参数无效时返回 0。
 */
uintptr_t flyos_port_init_stack(void *stack_buffer, size_t stack_size, flyos_task_proc_t entry, void *param);

/**
 * @brief 冻结回调与保护布局。
 *
 * @param[in] config 已通过内核入口校验的非空配置，描述只在调用期间借用。
 * @return 布局合法并已复制返回 true，配置无效返回 false。
 * @note 启动时另行检查静态底图及平台就绪状态。
 */
bool flyos_port_configure(const flyos_kernel_config_t *config);

/**
 * @brief 检查候选栈、前置保护区与可信存储的边界。
 *
 * @param[in] stack 栈首地址，须满足内核对齐要求。
 * @param[in] bytes 栈容量，单位为字节，包含保护字。
 * @param[in] guard 紧贴栈底的保护区首地址，无保护区时为 NULL。
 * @param[in] guard_bytes 保护区字节数，无保护区时为零。
 * @return 几何约束及存储冲突检查通过时返回 true，否则返回 false。
 */
bool flyos_port_stack_valid(const void *stack, size_t bytes, const void *guard, size_t guard_bytes);

/* --------------------------------------------------------------------------------- */
/* 临界区与切换请求 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 检查特权线程和阻塞所需的中断状态。
 *
 * @param[in] can_block 为 true 时要求 BASEPRI、PRIMASK、FAULTMASK 和临界区嵌套计数均为零。
 * @return 调用者为特权线程且满足屏蔽要求时返回 true，否则返回 false。
 */
bool flyos_port_thread_valid(bool can_block);

/**
 * @brief 提高 BASEPRI 并保留原屏蔽状态。
 *
 * @return 原 BASEPRI，配对退出时按后进先出恢复。
 */
uint32_t flyos_port_enter_critical(void);

/**
 * @brief 配对恢复 BASEPRI，保留外层屏蔽。
 *
 * @param[in] level 配对入口返回的 BASEPRI。
 */
void flyos_port_exit_critical(uint32_t level);

/**
 * @brief 进入节拍处理所需的互斥区。
 *
 * @return 原屏蔽值或硬件互斥标记，须原样交给 flyos_port_exit_tick()。调用上下文错误时触发故障。
 */
uint32_t flyos_port_enter_tick(void);

/**
 * @brief 结束节拍处理，恢复进入时的中断屏蔽状态。
 *
 * @param[in] level 本次 flyos_port_enter_tick() 的返回值。
 * @param[in] reschedule 有任务需要重新选择时为 true。
 */
void flyos_port_exit_tick(uint32_t level, bool reschedule);

/**
 * @brief 请求 PendSV。调用者须已核对身份，实际切换由异常优先级决定。
 */
void flyos_port_pend_switch(void);

/**
 * @brief 挂起 PendSV，请求任务切换。
 *
 * @note 实际切换时刻受中断屏蔽与异常优先级约束。
 */
void flyos_port_yield(void);

/* --------------------------------------------------------------------------------- */
/* 域状态与期限检查 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 查询任务绑定的域是否处于 ACTIVE 阶段。
 *
 * @param[in] owner 可信任务句柄，查询期间由调度路径保证稳定。
 * @return 执行中或被抢占的活动域返回 true，无绑定或其他阶段返回 false。
 */
bool flyos_port_domain_active(const flyos_task_t *owner);

/**
 * @brief 检查所有已接纳且未收尾的域是否到期。
 *
 * @note 可丢弃的活动域请求调度，已返回的可丢弃域留给父任务收尾。其他到期情况进入保护故障。
 */
void flyos_port_domains_check(void);

/* ================================================================================= */
/* 异常入口与现场交接 */
/* ================================================================================= */

/**
 * @brief 校验旧 PSP 的完整保存空间。
 *
 * @param[in] sp 当前硬件 PSP 帧。
 * @param[in] exc_return 硬件异常返回值。
 * @return 未绑定域时返回可信 SP 存储地址，已绑定域时返回 NULL 并在保存后复核。
 * @note 完整范围通过后，汇编才可保存软件现场或触发 FP 惰性保存。
 */
uintptr_t *flyos_port_context_validate(uintptr_t sp, uint32_t exc_return);

/**
 * @brief 保存当前身份的 SP，域现场与父现场分开。
 *
 * @param[in] saved_sp 汇编已完成整数及条件 FP 保存的软件 SP。
 * @note ACTIVE 域只更新域 SP，保留可信父 SP。
 */
void flyos_port_context_save(uintptr_t saved_sp);

/**
 * @brief 安装可信映射，校验目标帧后交出 SP。
 *
 * @param[in] context 来自调度选择或当前任务的可信上下文。
 * @return 完成映射安装与帧校验的软件 SP，失败不返回。
 */
uintptr_t flyos_port_context_select(flyos_context_t *context);

/**
 * @brief 校验 SVC 帧、固定来源与域阶段。
 *
 * @param[in] sp START 使用 MSP，ENTER/RETURN 使用 PSP 的硬件帧地址。
 * @param[in] exc_return 对应栈的线程异常返回编码。
 * @return 已校验的内部动作编号，非法帧、来源或阶段不返回。
 */
uint32_t flyos_port_svc_prepare(uintptr_t sp, uint32_t exc_return);

/**
 * @brief 分派已校验的 SVC 动作，并安装目标映射。
 *
 * @param[in] saved_sp ENTER 时为父任务的软件帧地址，START 和 RETURN 不使用该值。
 * @param[in] action 由 flyos_port_svc_prepare() 返回的内部动作号。
 * @return 可供异常恢复的目标软件帧地址。动作、身份或帧无效时进入保护故障。
 */
uintptr_t flyos_port_svc_dispatch(uintptr_t saved_sp, uint32_t action);

/* --------------------------------------------------------------------------------- */
/* 汇编调用点与续址 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 重建 MSP 并执行固定 START SVC。
 */
void flyos_port_start_first_task(void) __attribute__((noreturn));

/**
 * @brief 启动 SVC 的固定续址。
 */
void flyos_port_start_resume(void);

/**
 * @brief 从固定 ENTER SVC 进入受限域。
 */
void flyos_port_domain_enter(void);

/**
 * @brief 从固定 RETURN SVC 恢复可信父现场。
 */
void flyos_port_domain_return(void) __attribute__((noreturn));

/**
 * @brief ENTER SVC 的固定续址。
 */
void flyos_port_domain_enter_resume(void);

/**
 * @brief RETURN SVC 的固定续址。
 */
void flyos_port_domain_return_resume(void);

/* --------------------------------------------------------------------------------- */
/* 故障出口 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 报告非法调用环境、调度状态或非预期返回。
 */
void flyos_port_context_fault(void) __attribute__((noreturn));

/**
 * @brief 报告不可恢复的栈或异常帧错误。
 */
void flyos_port_frame_fault(void) __attribute__((noreturn));

/**
 * @brief 锁存保护故障并停止执行。
 *
 * @param[in] reason 触发终止的内核故障类型。
 * @note 通用构型先关闭中断并通知回调。受监督目标机直接进入无栈终止路径。
 */
void flyos_port_protection_fault(flyos_fault_reason_t reason) __attribute__((noreturn));

/* ================================================================================= */
/* 调度器提供的入口 */
/* ================================================================================= */

/**
 * @brief 建立统一基准并释放首轮任务。
 */
void flyos_context_start(void);

/**
 * @brief 处理周期释放、截止诊断和抢占请求。
 */
void flyos_systick_handler(void);

/**
 * @brief 选择最高优先级 READY 任务。
 * @return 已确认栈保护字完整的上下文，供 PendSV 直接恢复。
 */
flyos_context_t *flyos_context_switch(void);

/**
 * @brief 向端口借出可信父现场。
 *
 * @return 当前永久上下文，启动前未选择任务时为 NULL。
 * @note 仅在已串行化的端口切换路径调用。
 */
flyos_context_t *flyos_context_current(void);

/**
 * @brief 取得当前任务的可信身份。
 *
 * @return 启动后为内核持有的父任务句柄，启动前为 NULL。
 * @note 受限域执行期间仍指向所属父任务。仅供已串行化的端口切换路径使用。
 */
flyos_task_t *flyos_context_owner(void);

/**
 * @brief 读取调度与受限域共用的单调时钟。
 *
 * @return 绝对微秒时刻。时钟倒退时进入时钟故障，不返回。
 * @note 仅在已串行化的调度、PendSV 或 SVC 路径调用。高优先级中断与时钟回调不得重入。
 */
uint64_t flyos_clock_sample(void);

/**
 * @brief 检查候选存储与已注册的栈、保护区及内核状态的交集。
 *
 * @param[in] begin 候选区间的起始地址。
 * @param[in] end 候选区间的结束地址，不含该字节。
 * @return 范围无效或相交时返回 true，范围有效且无交集时返回 false。
 */
bool flyos_task_storage_overlaps(uintptr_t begin, uintptr_t end);

#if FLYOS_SAFETY_ENABLE
/**
 * @brief 取得当前可信父任务的静态优先级。
 *
 * @return 所属用户任务的优先级。未选择任务或当前为 idle 时进入上下文故障。
 */
uint32_t flyos_current_user_priority(void);

/* ================================================================================= */
/* 受限域的监督交接 */
/* ================================================================================= */

/**
 * @brief 在发布域活动状态前，按父任务硬限截短域预算。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] remaining_us 域截止减去接纳时逻辑时刻的微秒数。
 * @param[in] sampled_us 读取逻辑时钟前取得的原始微秒计数。
 * @note 此时尚无可信父帧，超时按不可恢复故障处理。
 */
void flyos_domain_set_deadline(uint32_t slot, uint64_t remaining_us, uint32_t sampled_us);

/**
 * @brief 在可信父任务完成收尾时撤销必需域的期限。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @note 域未接纳或已经到期时进入域故障。
 */
void flyos_domain_clear_deadline(uint32_t slot);

/**
 * @brief 检查父任务是否还有足够时间撤销域映射并完成可信收尾。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] remaining_us 域截止减去接纳时逻辑时刻的微秒数。
 * @param[in] sampled_us 读取逻辑时钟前取得的原始微秒计数。
 * @return 本轮活动且预算与恢复预留均能容纳时返回 true，否则返回 false。
 */
bool flyos_domain_has_recovery_time(uint32_t slot, uint64_t remaining_us, uint32_t sampled_us);

/**
 * @brief 允许在域超时后切回已保存的可信父帧。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] parent_saved_us ENTER 保存可信父帧时的原始计数。
 */
void flyos_domain_allow_recovery(uint32_t slot, uint32_t parent_saved_us);

/**
 * @brief 核对可丢弃域的原始计数截止点。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @return 到期返回 true，未到期返回 false。域状态错误时进入域故障。
 */
bool flyos_domain_deadline_expired(uint32_t slot);

/**
 * @brief 收尾时再次检查截止，并保留本次启动内的隔离记录。
 *
 * @param[in] slot 已配置的非空闲任务优先级。
 * @param[in] rejected 端口已丢弃调用或逻辑时钟到期时为 true。
 * @return 必须隔离该域返回 true，仍可提交候选结果返回 false。
 */
bool flyos_domain_finish_recovery(uint32_t slot, bool rejected);

/* --------------------------------------------------------------------------------- */
/* 快速比较与参考时钟中断 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 读取快速比较中断的重装间隔。
 *
 * @return 已冻结的间隔，单位为微秒。装载策略前为零。
 */
uint32_t flyos_monitor_interval(void);

/**
 * @brief 由快速比较中断按固定槽数检查节拍、参考事件与任务期限。
 *
 * @note 可丢弃域到期只请求调度。该中断不写调度表，不切换 MPU。
 */
void flyos_monitor_poll(void);

/**
 * @brief 用相邻参考事件检查主计数速率及快速监督进度。
 *
 * @param[in] reference_ticks 参考计数器当前值，按 32 位无符号差计算增量。
 * @note 首次采样只建立基准，之后每个参考间隔都必须观察到新的比较进度。
 */
void flyos_monitor_reference(uint32_t reference_ticks);

/* --------------------------------------------------------------------------------- */
/* 板级计时与故障出口 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 直接读取原始计数器，不调用调度时钟回调。
 *
 * @return 单位为微秒的原始计数低字。允许自然回绕。
 */
uint32_t flyos_monitor_counter(void);

/**
 * @brief 按冻结的间隔装载快速比较并启动参考中断。
 *
 * @return 两路均准备好返回 true，失败返回 false，调用方须停止启动。
 */
bool flyos_monitor_arm(void);

/**
 * @brief 从固定致命入口锁存首因并终止当前通道。
 *
 * @param[in] cause 非零诊断码，值来自端口故障或监督检查。
 * @param[in] slot 受影响的任务优先级，系统级故障用 FLYOS_MONITOR_SYSTEM。
 * @note 该入口不返回，硬件实现不得依赖当前线程栈。
 */
_Noreturn void flyos_monitor_trip(uint32_t cause, uint32_t slot);
#endif /* FLYOS_SAFETY_ENABLE */

#endif /* FLYOS_PORT_H */
