/**
 * @file flyos_port.h
 * @brief 内核与平台端口的私有接口。
 */
#ifndef FLYOS_PORT_H
#define FLYOS_PORT_H

#include "flyos.h"

/*===========================================================================
 * 异常帧布局与平台常量
 *===========================================================================*/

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
#ifndef FLYOS_PORT_MPU_REGIONS
#if defined(FLYOS_PLATFORM_S32K34X)
#define FLYOS_PORT_MPU_REGIONS 16
#elif defined(FLYOS_PLATFORM_STM32F4)
#define FLYOS_PORT_MPU_REGIONS 8
#else
#error "Select the S32K34x or STM32F4 port"
#endif
#endif

/*===========================================================================
 * 永久上下文描述
 *===========================================================================*/

typedef struct {
    uintptr_t saved_sp;    /* r4..r11和EXC_RETURN的软件现场起点。 */
    uintptr_t stack_begin; /* 排除底部保护字后的可用栈左边界。 */
    uintptr_t stack_end;   /* 排除顶部保护字后的可用栈右边界。 */
    uintptr_t guard_base;  /* 前置 MPU guard 基址。 */
    size_t    guard_size;  /* 前置MPU guard字节数。 */
} flyos_context_t;         /* 任务保存现场。 */

/*===========================================================================
 * 调用现场与临界区接口
 *===========================================================================*/

/**
 * @brief 检查特权线程和阻塞所需的中断状态。
 *
 * @param[in] can_block 为true时还要求BASEPRI/PRIMASK/FAULTMASK均为0。
 * @return true 为特权线程及屏蔽状态满足要求。
 * @note can_block 为 true 时，还要求软件临界区嵌套为零。
 */
bool flyos_port_thread_valid(bool can_block);

/**
 * @brief 核对 ISR 身份、优先级分组及调用阈值。
 *
 * @return true 为异常身份、优先级及分组满足调用要求。
 */
bool flyos_port_isr_valid(void);

/**
 * @brief 提高 BASEPRI 并保留原屏蔽状态。
 *
 * @return 原 BASEPRI；配对退出时按后进先出恢复。
 */
uint32_t flyos_port_enter_critical(void);

/**
 * @brief 配对恢复 BASEPRI，保留外层屏蔽。
 *
 * @param[in] level 配对入口返回的 BASEPRI。
 */
void flyos_port_exit_critical(uint32_t level);

/*===========================================================================
 * 平台初始化与调度启动接口
 *===========================================================================*/

/**
 * @brief 配置异常优先级、栈对齐及 FPU。
 */
void flyos_port_init(void);

/**
 * @brief 平台初始化异常优先级前停止 SysTick。
 */
void flyos_port_stop_tick(void);

/**
 * @brief 返回已建立的 CPU 时钟，单位 Hz。
 *
 * @return 已建立的 CPU 时钟，单位 Hz。
 */
uint32_t flyos_port_get_cpu_clock_hz(void);

/**
 * @brief 校验启动现场、时钟及保护底图，成功后预装 SysTick 重载值。
 * @return true 为重载值已预装，保护模式下底图已封存。
 */
bool flyos_port_start_ready(void);

/**
 * @brief 屏蔽调度异常、清除挂起并进入首任务汇编入口。
 * @note 仅在 start_ready 通过后调用；成功不返回。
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

/**
 * @brief 重建 MSP 并执行固定 START SVC。
 */
void flyos_port_start_first_task(void) __attribute__((noreturn));

/**
 * @brief 启动 SVC 的固定续址。
 */
void flyos_port_start_resume(void);

/**
 * @brief 挂起 PendSV，请求任务切换。
 * @note 实际切换时刻受中断屏蔽与异常优先级约束。
 */
void flyos_port_yield(void);

/*===========================================================================
 * 内核与移植层上下文接口
 *===========================================================================*/

/**
 * @brief 向端口借出可信父现场。
 *
 * @return 当前永久上下文；启动前未选择任务时为NULL。
 * @note 仅在已串行化的端口切换路径调用。
 */
flyos_context_t *flyos_context_current(void);

/**
 * @brief 向端口借出当前可信 owner。
 * @note 仅在已串行化的端口切换路径调用。
 */
flyos_task_t *flyos_context_owner(void);

/**
 * @brief 建立统一基准并释放首轮任务。
 */
void flyos_context_start(void);

/**
 * @brief 选择最高优先级 READY 任务。
 */
void flyos_context_switch(void);

/**
 * @brief 校验旧 PSP 的完整保存空间。
 *
 * @param[in] sp 当前硬件PSP帧。
 * @param[in] exc_return 硬件异常返回值。
 * @note 完整范围通过后，汇编才可保存软件现场或触发 FP 惰性保存。
 */
void flyos_port_context_validate(uintptr_t sp, uint32_t exc_return);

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
 * @return 完成映射安装与帧校验的软件 SP；失败不返回。
 */
uintptr_t flyos_port_context_select(void);

/*===========================================================================
 * 周期时基入口
 *===========================================================================*/

/**
 * @brief 处理周期释放、截止诊断和抢占请求。
 */
void flyos_systick_handler(void);

/*===========================================================================
 * 初始任务栈接口
 *===========================================================================*/

/**
 * @brief 构造初始软件帧与硬件帧，保留保护字。
 *
 * @param[in,out] stack_buffer 非空、永久有效、8字节对齐的独占栈。
 * @param[in] stack_size 栈字节数，至少256且8的倍数。
 * @param[in] entry 非空且不得返回的入口。
 * @param[in] param 传给入口的永久上下文，允许为空。
 * @return 初始软件 SP；参数无效时返回 0。
 */
uintptr_t flyos_port_init_stack(void *stack_buffer, size_t stack_size, flyos_task_proc_t entry, void *param);

/*===========================================================================
 * 保护配置与存储边界接口
 *===========================================================================*/

/**
 * @brief 冻结保护布局及回调配置。
 * @return true 为配置已冻结；失败不发布本次配置。
 * @note ready 回调及静态底图封存在 start 阶段检查。
 */
bool flyos_port_configure(const flyos_kernel_config_t *config);

/**
 * @brief 检查永久栈、guard 几何及存储冲突。
 * @return true 为栈布局合法且无存储冲突。
 */
bool flyos_port_stack_valid(const void *stack, size_t bytes, const void *guard, size_t guard_bytes);

/**
 * @brief 检查架构私有状态的存储冲突。
 * @return true 为与架构私有状态存储相交。
 */
bool flyos_port_storage_overlaps(uintptr_t begin, uintptr_t end);

/**
 * @brief 检查候选与任务栈、guard 及内核元数据是否相交。
 * @return true 为相交或无效范围。
 */
bool flyos_task_storage_overlaps(uintptr_t begin, uintptr_t end);

/*===========================================================================
 * 固定SVC与受限域接口
 *===========================================================================*/

/**
 * @brief 校验 SVC 帧、固定来源与域阶段。
 *
 * @param[in] sp START 使用 MSP，ENTER/RETURN 使用 PSP 的硬件帧地址。
 * @param[in] exc_return 对应栈的线程异常返回编码。
 * @return 已校验的内部动作编号；非法帧、来源或阶段不返回。
 */
uint32_t flyos_port_svc_prepare(uintptr_t sp, uint32_t exc_return);

/**
 * @brief 分派 START/ENTER/RETURN 并选择目标现场。
 * @return 完成权限安装与帧校验的目标软件 SP；失败不返回。
 */
uintptr_t flyos_port_svc_dispatch(uintptr_t saved_sp, uint32_t action);

/**
 * @brief 查询 owner 是否处于 ACTIVE，包含被抢占状态。
 * @return true 为 owner 的域处于 ACTIVE，包含被抢占状态。
 */
bool flyos_port_domain_active(const flyos_task_t *owner);

/**
 * @brief 检查 PREPARED、ACTIVE 和 RETURNING 中所有域的绝对截止。
 * @note now >= deadline 即故障；检测延迟受检查周期及中断屏蔽影响。
 */
void flyos_port_domains_check(void);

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

/*===========================================================================
 * 不可恢复故障接口
 *===========================================================================*/

/**
 * @brief 报告不可恢复的栈或现场错误。
 */
void flyos_port_fault(void) __attribute__((noreturn));

/**
 * @brief 关闭 IRQ，调用项目策略后永久停止。
 */
void flyos_port_protection_fault(flyos_fault_reason_t reason) __attribute__((noreturn));

#endif
