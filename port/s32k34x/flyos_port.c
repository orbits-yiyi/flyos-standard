/**
 * @file flyos_port.c
 * @brief S32K34x Cortex-M7 平台移植。
 */
#include "flyos_port.h"
#ifdef FLYOS_PORT_CORE_HEADER
#include FLYOS_PORT_CORE_HEADER
#else
#error "Inject this platform's CMSIS device header with FLYOS_PORT_CORE_HEADER"
#endif

/*===========================================================================
 * 平台能力与参数校验
 *===========================================================================*/

#if __CORTEX_M != 7U
#error "s32k34x requires its Cortex-M7 CMSIS device header"
#endif
#if __NVIC_PRIO_BITS != FLYOS_PORT_NVIC_PRIORITY_BITS
#error "Configured priority width does not match the CMSIS device"
#endif
#if FLYOS_FPU_ENABLE && (!defined(__FPU_PRESENT) || __FPU_PRESENT != 1)
#error "FLYOS_FPU_ENABLE requires an FPU-capable device"
#endif
#ifndef FLYOS_CPU_CLOCK_HZ
#define FLYOS_CPU_CLOCK_HZ 160000000U
#endif

/*===========================================================================
 * 异常优先级与FPU常量
 *===========================================================================*/

#define FLYOS_KERNEL_PRIORITY ((1U << FLYOS_PORT_NVIC_PRIORITY_BITS) - 1U)
#define FLYOS_PRIORITY_SHIFT  (8U - FLYOS_PORT_NVIC_PRIORITY_BITS)
#define FLYOS_FPU_CPACR_MASK  UINT32_C(0x00F00000)

/*===========================================================================
 * 临界区私有状态
 *===========================================================================*/

static uint32_t critical_nesting __attribute__((section(".bss.flyos_privileged")));

/*===========================================================================
 * 私有状态存储边界
 *===========================================================================*/

/**
 * @brief 检查架构私有状态的存储冲突。
 * @param[in] begin 候选半开区间起点。
 * @param[in] end 候选半开区间终点。
 * @return true 为与架构私有状态存储相交。
 */
bool flyos_port_storage_overlaps(uintptr_t begin, uintptr_t end)
{
    return begin < (uintptr_t)(&critical_nesting + 1) && (uintptr_t)&critical_nesting < end;
}

/*===========================================================================
 * 调用现场校验
 *===========================================================================*/

/**
 * @brief 检查特权线程和阻塞所需的中断状态。
 *
 * @param[in] can_block 是否必须允许调度中断推进。
 * @return true 为特权线程及屏蔽状态满足要求。
 */
bool flyos_port_thread_valid(bool can_block)
{
    uint32_t exception = __get_IPSR();
    uint32_t control   = __get_CONTROL();
    if (exception != 0U || (control & 1U) != 0U) {
        return false;
    }
    if (can_block) {
        uint32_t primask   = __get_PRIMASK();
        uint32_t basepri   = __get_BASEPRI();
        uint32_t faultmask = __get_FAULTMASK();
        if (primask != 0U || basepri != 0U) {
            return false;
        }
        if (faultmask != 0U || critical_nesting != 0U) {
            return false;
        }
    }
    return true;
}

/**
 * @brief 核对 ISR 身份、优先级分组及调用阈值。
 *
 * @return true 为异常身份、优先级及分组满足调用要求。
 * @note NVIC 逻辑优先级须与右移后的 BASEPRI 阈值比较。
 */
bool flyos_port_isr_valid(void)
{
    uint32_t exception = __get_IPSR();
    if (exception == 0U) {
        return false;
    }
    if (exception < 16U) {
        if (exception != 14U && exception != 15U) {
            return false;
        }
    }
    uint32_t grouping = NVIC_GetPriorityGrouping();
    if (grouping != FLYOS_PORT_PRIORITY_GROUPING) {
        return false;
    }
    IRQn_Type irq      = (IRQn_Type)((int32_t)exception - 16);
    uint32_t  priority = NVIC_GetPriority(irq);
    return priority >= (FLYOS_MAX_SYSCALL_PRIORITY >> FLYOS_PRIORITY_SHIFT);
}

/*===========================================================================
 * 临界区实现
 *===========================================================================*/

/**
 * @brief 提高 BASEPRI 并保留原屏蔽状态。
 *
 * @return 原 BASEPRI；配对退出时按后进先出恢复。
 */
uint32_t flyos_port_enter_critical(void)
{
    bool context_valid = flyos_port_thread_valid(false);
    if (!context_valid) {
        context_valid = flyos_port_isr_valid();
    }
    if (!context_valid) {
        flyos_port_fault();
    }
    /* 短暂屏蔽 IRQ，更新 BASEPRI 与嵌套计数后恢复原屏蔽。 */
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    uint32_t original = __get_BASEPRI();
    if (original == 0U || original > FLYOS_MAX_SYSCALL_PRIORITY) {
        __set_BASEPRI(FLYOS_MAX_SYSCALL_PRIORITY);
    }
    __DSB();
    __ISB();
    if (critical_nesting == UINT32_MAX) {
        flyos_port_fault();
    }
    critical_nesting++;
    __set_PRIMASK(primask);
    return original;
}

/**
 * @brief 配对恢复 BASEPRI，保留外层屏蔽。
 *
 * @param[in] level 配对入口返回的 BASEPRI。
 */
void flyos_port_exit_critical(uint32_t level)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (critical_nesting == 0U) {
        flyos_port_fault();
    }
    critical_nesting--;
    __set_BASEPRI(level);
    __DSB();
    __ISB();
    __set_PRIMASK(primask);
}

/*===========================================================================
 * 移植层初始化
 *===========================================================================*/

/**
 * @brief 配置异常优先级、栈对齐及 FPU。
 * @note SVC 优先级最高，SysTick/PendSV 最低；此处不启动时基。
 */
void flyos_port_init(void)
{
    SysTick->CTRL  = 0U;
    SCB->ICSR      = SCB_ICSR_PENDSVCLR_Msk | SCB_ICSR_PENDSTCLR_Msk;
    SCB->CCR      |= SCB_CCR_STKALIGN_Msk;
    NVIC_SetPriorityGrouping(FLYOS_PORT_PRIORITY_GROUPING);
    NVIC_SetPriority(PendSV_IRQn, FLYOS_KERNEL_PRIORITY);
    NVIC_SetPriority(SysTick_IRQn, FLYOS_KERNEL_PRIORITY);
    NVIC_SetPriority(SVCall_IRQn, 0U);
#if FLYOS_FPU_ENABLE
    /* 先开放 CP10/CP11，再同步取指；ASPEN/LSPEN 允许硬件保留扩展帧空间并按需实际保存低 FP 寄存器。 */
    SCB->CPACR |= FLYOS_FPU_CPACR_MASK;
    __DSB();
    __ISB();
    FPU->FPCCR |= FPU_FPCCR_ASPEN_Msk | FPU_FPCCR_LSPEN_Msk;
#endif
    critical_nesting = 0U;
}

/*===========================================================================
 * 平台时钟与调度启动
 *===========================================================================*/

/**
 * @brief 返回已建立的 CPU 时钟，单位 Hz。
 *
 * @return 已建立的 CPU 时钟，单位 Hz。
 */
__attribute__((weak)) uint32_t flyos_port_get_cpu_clock_hz(void)
{
    return FLYOS_CPU_CLOCK_HZ;
}

/**
 * @brief 启动 SysTick 并进入首任务汇编入口。
 */
void flyos_port_start_scheduler(void)
{
    uint32_t clock_hz = flyos_port_get_cpu_clock_hz();
    uint32_t cycles   = clock_hz / FLYOS_TICK_RATE_HZ;
    /* BASEPRI 保持到首现场就绪；汇编会恢复全局 IRQ，使高于阈值的中断和最高优先级 SVC 可执行。 */
    __disable_irq();
    __set_BASEPRI(FLYOS_MAX_SYSCALL_PRIORITY);
    SCB->ICSR     = SCB_ICSR_PENDSVCLR_Msk | SCB_ICSR_PENDSTCLR_Msk;
    SysTick->LOAD = cycles - 1U;
    SysTick->VAL  = 0U;
    SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_TICKINT_Msk | SysTick_CTRL_ENABLE_Msk;
    flyos_port_start_first_task();
}

/*===========================================================================
 * 任务切换请求
 *===========================================================================*/

/**
 * @brief 挂起 PendSV，请求任务切换。
 */
void flyos_port_yield(void)
{
    bool context_valid = flyos_port_thread_valid(false);
    if (!context_valid) {
        context_valid = flyos_port_isr_valid();
    }
    if (!context_valid) {
        flyos_port_fault();
    }
    SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
    __DSB();
    __ISB();
}
