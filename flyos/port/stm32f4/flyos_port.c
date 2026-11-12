/**
 * @file flyos_port.c
 * @brief STM32F4的FlyOS移植层实现
 * @version 1.0.0
 * @author  yiyi
 * @date    2024-6-21
 * @details 概述
 *              本文件实现STM32F4(ARM Cortex-M4)的FlyOS移植层代码。
 *              包括临界区管理、任务栈初始化、移植层硬件
 */

#include "../flyos_port.h"
#include "../../flyos_kernel.h"

#if (FLYOS_PLATFORM == FLYOS_PLATFORM_STM32F4)

/* STM32 HAL头文件 */
#ifdef FLYOS_PORT_CORE_HEADER
#include FLYOS_PORT_CORE_HEADER
#else
#include "stm32f4xx.h"
#endif

/*===========================================================================*/
/* 当前TCB指针                                                               */
/*===========================================================================*/

#if __NVIC_PRIO_BITS != FLYOS_PORT_NVIC_PRIORITY_BITS
#error "Configured priority width does not match the CMSIS device"
#endif
#if FLYOS_FPU_ENABLE && (!defined(__FPU_PRESENT) || __FPU_PRESENT != 1)
#error "FLYOS_FPU_ENABLE requires an FPU-capable device"
#endif

volatile void *volatile px_current_tcb = NULL;

/*===========================================================================*/
/* 临界区实现                                                                */
/*===========================================================================*/

/**
 * @brief 临界区嵌套计数器
 */
static volatile uint32_t ux_critical_nesting = 0;

/* 仅用于端口内部的上下文检查与不可返回错误出口。 */
void        prv_task_exit_error(void) FLYOS_NORETURN;
extern void flyos_port_start_first_task(void) FLYOS_NORETURN;

/**
 * @brief 检查内核接口的调用上下文
 *
 * @details 非特权线程或不允许访问内核的中断进入不可返回错误出口。
 */
static void prv_check_api_context(void)
{
	uint32_t exception = __get_IPSR();

	if (exception == 0) {
		if ((__get_CONTROL() & 1U) != 0) {
			prv_task_exit_error();
		}
		return;
	}

	/* 外部中断的异常编号从 16 开始；内核只允许 SysTick 和 PendSV。 */
	if (exception < 16U) {
		if (exception != (uint32_t)(SysTick_IRQn + 16) && exception != (uint32_t)(PendSV_IRQn + 16)) {
			prv_task_exit_error();
		}
	}
	IRQn_Type irq = (IRQn_Type)((int32_t)exception - 16);
	if (NVIC_GetPriorityGrouping() != FLYOS_PORT_PRIORITY_GROUPING ||
	    NVIC_GetPriority(irq) < (configMAX_SYSCALL_INTERRUPT_PRIORITY >> (8 - FLYOS_PORT_NVIC_PRIORITY_BITS))) {
		prv_task_exit_error();
	}
}

/**
 * @brief 读取并提升BASEPRI
 * @return 原BASEPRI值
 */
uint32_t ul_port_raise_basepri(void)
{
	uint32_t pri_mask = __get_PRIMASK();
	__disable_irq();
	uint32_t ul_original_basepri = __get_BASEPRI();

	/* BASEPRI 数值越小屏蔽越严格，不能放宽外层已存在的屏蔽。 */
	if (ul_original_basepri == 0 || ul_original_basepri > configMAX_SYSCALL_INTERRUPT_PRIORITY) {
		__set_BASEPRI(configMAX_SYSCALL_INTERRUPT_PRIORITY);
	}
	__DSB();
	__ISB();
	__set_PRIMASK(pri_mask);
	return ul_original_basepri;
}

/**
 * @brief 提升BASEPRI以禁用中断，禁用RTOS系统调用中断
 */
void v_port_raise_basepri(void)
{
	(void)ul_port_raise_basepri();
}

/**
 * @brief 设置BASEPRI值
 * @param ul_new_mask_value 新的BASEPRI值（0 = 使能所有中断）
 */
void v_port_set_basepri(uint32_t ul_new_mask_value)
{
	uint32_t pri_mask = __get_PRIMASK();
	__disable_irq();
	__set_BASEPRI(ul_new_mask_value);
	__DSB();
	__ISB();
	__set_PRIMASK(pri_mask);
}

/**
 * @brief 进入临界区
 */
flyos_base_t flyos_enter_critical(void)
{
	prv_check_api_context();
	uint32_t pri_mask = __get_PRIMASK();
	__disable_irq();

	/* 在优先级阈值处禁用中断 */
	uint32_t level = ul_port_raise_basepri();

	/* 递增嵌套计数器 */
	if (ux_critical_nesting == UINT32_MAX) {
		prv_task_exit_error();
	}
	ux_critical_nesting++;
	__set_PRIMASK(pri_mask);

	/* 返回之前的中断状态 */
	return level;
}

/**
 * @brief 退出临界区
 */
void flyos_exit_critical(flyos_base_t level)
{
	prv_check_api_context();
	uint32_t pri_mask = __get_PRIMASK();
	__disable_irq();

	/* 验证嵌套深度 */
	if (ux_critical_nesting == 0) {
		prv_task_exit_error();
	}

	/* 递减嵌套计数器，按逆序恢复对应调用的 BASEPRI。 */
	ux_critical_nesting--;
	v_port_set_basepri(level);
	__set_PRIMASK(pri_mask);
}

/**
 * @brief 从ISR进入临界区
 */
flyos_base_t flyos_enter_critical_from_isr(void)
{
	return flyos_enter_critical();
}

/**
 * @brief 从ISR退出临界区
 */
void flyos_exit_critical_from_isr(flyos_base_t level)
{
	flyos_exit_critical(level);
}

/**
 * @brief 获取临界区嵌套深度
 */
flyos_u32_t flyos_get_critical_nesting(void)
{
	return ux_critical_nesting;
}

/*===========================================================================*/
/* 移植层初始化                                                              */
/*===========================================================================*/

/**
 * @brief 初始化移植层硬件
 */
void flyos_port_init(void)
{
	prv_check_api_context();
	SysTick->CTRL = 0;
	SCB->ICSR     = SCB_ICSR_PENDSVCLR_Msk | SCB_ICSR_PENDSTCLR_Msk;

	/* 设置 PendSV、SysTick 为最低优先级，SVCall 为最高优先级。 */
	NVIC_SetPriorityGrouping(FLYOS_PORT_PRIORITY_GROUPING);
	NVIC_SetPriority(PendSV_IRQn, FLYOS_PORT_KERNEL_INTERRUPT_PRIORITY);
	NVIC_SetPriority(SysTick_IRQn, FLYOS_PORT_KERNEL_INTERRUPT_PRIORITY);
	NVIC_SetPriority(SVCall_IRQn, 0);

	/* 如果配置了FPU，则启用 */
#if FLYOS_FPU_ENABLE
	SCB->CPACR |= (0xFUL << 20);
	__DSB();
	__ISB();
	FPU->FPCCR |= FPU_FPCCR_ASPEN_Msk | FPU_FPCCR_LSPEN_Msk;
#endif

	/* 清除当前TCB指针 */
	px_current_tcb      = NULL;
	ux_critical_nesting = 0;
}

/*===========================================================================*/
/* 栈初始化                                                                  */
/*===========================================================================*/

/**
 * @brief 任务退出错误处理
 * @note 任务不应返回，此函数捕获编程错误
 */
void prv_task_exit_error(void)
{
	/* 错误钩子即使返回，也不能继续执行损坏的上下文。 */
	__disable_irq();
	flyos_assert_failed(__FILE__, __LINE__);
	while (1) {
		__WFI();
	}
}

/**
 * @brief 获取空闲任务的静态栈缓冲区
 *
 * @details 返回可用栈起始地址，容量至少为 FLYOS_IDLE_STACK_SIZE。
 */
void *flyos_port_get_idle_stack(void)
{
	static flyos_u8_t idle_task_stack[FLYOS_IDLE_STACK_SIZE] FLYOS_ALIGNED(FLYOS_BYTE_ALIGNMENT);
	return idle_task_stack;
}

/**
 * @brief 初始化任务栈
 */
void *flyos_port_init_stack(void *stack_buffer, flyos_u32_t stack_size, void (*entry)(void *), void *param)
{
	/* 初始现场为 8 字硬件帧和 9 字软件帧，另留对齐及保护空间。 */
	const size_t minimum_size = 17U * sizeof(uint32_t) + FLYOS_BYTE_ALIGNMENT;
	if (stack_buffer == NULL || entry == NULL) {
		return NULL;
	}
	if (stack_size < minimum_size) {
		return NULL;
	}
	if (((uintptr_t)stack_buffer % FLYOS_BYTE_ALIGNMENT) != 0 || (stack_size % FLYOS_BYTE_ALIGNMENT) != 0) {
		return NULL;
	}

	uint32_t *px_top_of_stack = (uint32_t *)((uint8_t *)stack_buffer + stack_size);

#if FLYOS_USE_STACK_CHECK
	/* 设置顶部保护魔数（在最高地址） */
	px_top_of_stack--;
	*px_top_of_stack = FLYOS_TASK_STACK_MAGIC_TOP;
#endif

	/* 对齐栈指针到8字节（AAPCS要求） */
	px_top_of_stack = (uint32_t *)(((uintptr_t)px_top_of_stack) & ~(uintptr_t)(FLYOS_BYTE_ALIGNMENT - 1));
	px_top_of_stack--;

	/* ----------------------------- 硬件异常帧（Cortex-M自动保存） -------------------------------- */

	/* xPSR - 设置Thumb位（位24） */
	*px_top_of_stack = 0x01000000UL;
	px_top_of_stack--;

	/* PC - 任务入口点（清除LSB以适应Thumb模式） */
	*px_top_of_stack = ((uint32_t)(uintptr_t)entry) & 0xFFFFFFFEUL;
	px_top_of_stack--;

	/* LR - 任务退出错误处理 */
	*px_top_of_stack = (uint32_t)(uintptr_t)prv_task_exit_error;
	px_top_of_stack--;

	/* R12 */
	*px_top_of_stack = 0x12121212UL;
	px_top_of_stack--;

	/* R3 */
	*px_top_of_stack = 0x03030303UL;
	px_top_of_stack--;

	/* R2 */
	*px_top_of_stack = 0x02020202UL;
	px_top_of_stack--;

	/* R1 */
	*px_top_of_stack = 0x01010101UL;
	px_top_of_stack--;

	/* R0 - 任务参数 */
	*px_top_of_stack = (uint32_t)(uintptr_t)param;
	px_top_of_stack--;

	/* -------------------------------- EXC_RETURN值 --------------------------------- */

	/* 线程模式，PSP，初始无FPU帧 */
	*px_top_of_stack = 0xFFFFFFFDUL;
	px_top_of_stack--;

	/* -------------------------- 软件帧（手动保存的寄存器） --------------------------- */

	/* 将R4-R11初始化为已知值以便调试 */
	/* R11 */
	*px_top_of_stack = 0x11111111UL;
	px_top_of_stack--;
	/* R10 */
	*px_top_of_stack = 0x10101010UL;
	px_top_of_stack--;
	/* R9 */
	*px_top_of_stack = 0x09090909UL;
	px_top_of_stack--;
	/* R8 */
	*px_top_of_stack = 0x08080808UL;
	px_top_of_stack--;
	/* R7 */
	*px_top_of_stack = 0x07070707UL;
	px_top_of_stack--;
	/* R6 */
	*px_top_of_stack = 0x06060606UL;
	px_top_of_stack--;
	/* R5 */
	*px_top_of_stack = 0x05050505UL;
	px_top_of_stack--;
	/* R4 */
	*px_top_of_stack = 0x04040404UL;

	/* 返回初始栈指针 */
	return px_top_of_stack;
}

/**
 * @brief 获取实际 CPU 时钟；使用方可覆盖此弱缺省实现
 */
FLYOS_WEAK uint32_t flyos_port_get_cpu_clock_hz(void)
{
	return FLYOS_CPU_CLOCK_HZ;
}

/*===========================================================================*/
/* 调度器启动                                                                */
/*===========================================================================*/

/**
 * @brief 启动调度器
 */
void flyos_port_start_scheduler(void)
{
	prv_check_api_context();
	uint32_t clock_hz = flyos_port_get_cpu_clock_hz();
	uint32_t cycles   = clock_hz / FLYOS_TICK_RATE_HZ;

	/* 验证首任务和 SysTick 周期，失败时保持时基关闭。 */
	uint32_t exception = __get_IPSR();
	if (exception != 0 || px_current_tcb == NULL) {
		prv_task_exit_error();
	}
	if (((const volatile flyos_tcb_t *)px_current_tcb)->stack_pointer == NULL || ux_critical_nesting != 0) {
		prv_task_exit_error();
	}
	if (cycles == 0) {
		prv_task_exit_error();
	}
	if (cycles - 1U > SysTick_LOAD_RELOAD_Msk || clock_hz % FLYOS_TICK_RATE_HZ != 0) {
		prv_task_exit_error();
	}

	/* 首任务 PSP 安装前屏蔽调度异常，优先级为零的 SVC 可启动任务。 */
	__disable_irq();
	__set_BASEPRI(configMAX_SYSCALL_INTERRUPT_PRIORITY);
	SCB->ICSR     = SCB_ICSR_PENDSVCLR_Msk | SCB_ICSR_PENDSTCLR_Msk;
	SysTick->LOAD = cycles - 1U;
	SysTick->VAL  = 0;
	SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_TICKINT_Msk | SysTick_CTRL_ENABLE_Msk;

	/* 汇编入口切换 MSP 后不再访问 C 栈帧。 */
	flyos_port_start_first_task();
}

/**
 * @brief 使用BASEPRI禁用中断
 */
void flyos_port_disable_interrupts(void)
{
	v_port_raise_basepri();
}

/**
 * @brief 使能中断
 */
void flyos_port_enable_interrupts(void)
{
	v_port_set_basepri(0);
}

/**
 * @brief 使用PendSV触发上下文切换
 */
void flyos_port_yield(void)
{
	prv_check_api_context();
	SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
	__DSB();
	__ISB();
}

/**
 * @brief 内存屏障
 */
void flyos_port_memory_barrier(void)
{
	__DMB();
}

/**
 * @brief 同步指令执行状态
 */
void flyos_port_instruction_barrier(void)
{
	__ISB();
}

/**
 * @brief 等待先前的数据访问完成
 */
void flyos_port_data_barrier(void)
{
	__DSB();
}

/**
 * @brief 系统滴答中断入口
 */
void flyos_systick_irq_handler(void)
{
	flyos_base_t level = flyos_enter_critical();
	flyos_systick_handler();
	flyos_exit_critical(level);
}

/* FLYOS_PLATFORM == FLYOS_PLATFORM_STM32F4 */
#endif
