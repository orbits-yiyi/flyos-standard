/**
 * @file flyos_port.c
 * @brief S32K34x的FlyOS移植层实现
 * @version 1.0.0
 * @author  yiyi
 * @date    2025-12-25
 * @details 概述
 *          本文件实现S32K34x（ARM Cortex-M7）平台下的FlyOS移植层代码。
 *          包括临界区管理、任务栈初始化、移植层硬件初始化等。
 */

#include "../flyos_port.h"
#include "../../flyos_kernel.h"

#ifdef FLYOS_PORT_CORE_HEADER
#include FLYOS_PORT_CORE_HEADER
#else
#error "Define FLYOS_PORT_CORE_HEADER as the CMSIS device header"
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
	/* 硬件异常帧固定八字节对齐；xPSR[9] 记录被硬件补齐的四字节。 */
	SCB->CCR |= SCB_CCR_STKALIGN_Msk;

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

#if !FLYOS_PORT_CONTEXT_HOOKS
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
#endif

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

	/* -------------------- 硬件异常帧（Cortex-M自动保存） --------------------- */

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

	/* ARM Cortex-M7使用惰性堆栈，硬件将在首次使用时自动保存/恢复FPU上下文，无需手动预留FPU帧空间 */

	/* === EXC_RETURN值 === */

	/* 线程模式，PSP，初始无FPU帧 */
	*px_top_of_stack = 0xFFFFFFFDUL;
	px_top_of_stack--;

	/* ----------------------- 软件帧（需手动保存） ----------------------- */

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

/*===========================================================================*/
/* 异常现场校验                                                              */
/*===========================================================================*/

/**
 * @brief 检查现场地址范围
 *
 * @details 范围采用左闭右开区间，先检查边界再计算剩余容量。
 * @note 现场校验及其调用链仅使用整数寄存器，避免触发惰性浮点保存。
 */
static __attribute__((target("general-regs-only")))
bool frame_range_valid(uintptr_t address, size_t bytes, uintptr_t begin, uintptr_t end)
{
	if (begin > end || address < begin) {
		return false;
	}
	return address <= end && bytes <= end - address;
}

/**
 * @brief 检查硬件异常现场
 *
 * @details 检查异常返回值、栈对齐、xPSR 和完整帧范围，包含硬件对齐补字。
 */
__attribute__((target("general-regs-only")))
bool flyos_frame_hardware_valid(uintptr_t sp, uint32_t exc_return, uintptr_t begin, uintptr_t end, bool psp)
{
	const size_t   extended_frame_bytes = 104U;
	const uint32_t xpsr_align           = 0x00000200U;
	uint32_t       basic_return         = psp ? 0xFFFFFFFDU : 0xFFFFFFF9U;
	if (exc_return != basic_return && exc_return != (basic_return & ~0x10U)) {
		return false;
	}
	size_t bytes = (exc_return & 0x10U) != 0U ? FLYOS_FRAME_BASIC_BYTES : extended_frame_bytes;
	if ((sp & 7U) != 0U) {
		return false;
	}
	if (!frame_range_valid(sp, bytes, begin, end)) {
		return false;
	}
	/* 基础与扩展帧的核心寄存器都从 SP 开始；xPSR 固定在 SP+28。 */
	uint32_t xpsr = ((const uint32_t *)sp)[7];
	if ((xpsr & FLYOS_FRAME_XPSR_THUMB) == 0U || (xpsr & 0x1FFU) != 0U) {
		return false;
	}
	if ((xpsr & xpsr_align) != 0U) {
		bytes += sizeof(uint32_t);
	}
	return frame_range_valid(sp, bytes, begin, end);
}

/**
 * @brief 检查当前现场是否允许保存
 *
 * @details 硬件现场有效后，检查栈底是否还有容纳软件现场的空间。
 */
__attribute__((target("general-regs-only")))
bool flyos_frame_save_valid(uintptr_t sp, uint32_t exc_return, uintptr_t begin, uintptr_t end)
{
	if (!flyos_frame_hardware_valid(sp, exc_return, begin, end, true)) {
		return false;
	}
	size_t bytes = FLYOS_FRAME_SOFTWARE_BYTES;
	if ((exc_return & 0x10U) == 0U) {
		/* 软件浮点现场包含 S16-S31，共 16 个寄存器。 */
		bytes += 16U * sizeof(uint32_t);
	}
	return sp - begin >= bytes;
}

/**
 * @brief 检查待恢复的完整现场
 *
 * @details 依次检查软件现场和硬件现场，读取寄存器前先验证地址范围。
 */
__attribute__((target("general-regs-only")))
bool flyos_frame_saved_valid(uintptr_t sp, uintptr_t begin, uintptr_t end)
{
	if ((sp & 3U) != 0U) {
		return false;
	}
	if (!frame_range_valid(sp, FLYOS_FRAME_SOFTWARE_BYTES, begin, end)) {
		return false;
	}
	uint32_t exc_return = ((const uint32_t *)sp)[8];
	size_t   bytes      = FLYOS_FRAME_SOFTWARE_BYTES;
	if ((exc_return & 0x10U) == 0U) {
		/* 跳过软件保存的 S16-S31 后才是硬件帧。 */
		bytes += 16U * sizeof(uint32_t);
	}
	if (!frame_range_valid(sp, bytes, begin, end)) {
		return false;
	}
	return flyos_frame_hardware_valid(sp + bytes, exc_return, begin, end, true);
}

/*===========================================================================*/
/* 上下文切换与 SVC 处理                                                     */
/*===========================================================================*/

#if !FLYOS_PORT_CONTEXT_HOOKS

/**
 * @brief 获取并检查当前任务
 *
 * @details 默认端口仅支持特权任务；任务或栈范围无效时停止执行。
 */
static __attribute__((target("general-regs-only")))
flyos_tcb_t *port_current_task(void)
{
	flyos_tcb_t *task = (flyos_tcb_t *)px_current_tcb;
	if (task == NULL || task->stack_base == NULL) {
		prv_task_exit_error();
	}
	if (task->stack_size > UINTPTR_MAX - (uintptr_t)task->stack_base) {
		prv_task_exit_error();
	}
	return task;
}

/**
 * @brief 检查当前任务的现场保存范围
 */
__attribute__((target("general-regs-only")))
void flyos_port_context_validate(uintptr_t sp, uint32_t exc_return)
{
	flyos_tcb_t *task  = port_current_task();
	uintptr_t    begin = (uintptr_t)task->stack_base;
	if (!flyos_frame_save_valid(sp, exc_return, begin, begin + task->stack_size)) {
		prv_task_exit_error();
	}
}

/**
 * @brief 记录当前任务已保存的栈指针
 */
void flyos_port_context_save(uintptr_t saved_sp)
{
	flyos_tcb_t *task   = port_current_task();
	task->stack_pointer = (void *)saved_sp;
}

/**
 * @brief 检查并选择待恢复的任务现场
 */
uintptr_t flyos_port_context_select(void)
{
	flyos_tcb_t *task     = port_current_task();
	uintptr_t    saved_sp = (uintptr_t)task->stack_pointer;
	uintptr_t    begin    = (uintptr_t)task->stack_base;
	if (!flyos_frame_saved_valid(saved_sp, begin, begin + task->stack_size)) {
		prv_task_exit_error();
	}
	__set_CONTROL(2U);
	__ISB();
	return saved_sp;
}

/**
 * @brief 检查 SVC 入口并确定现场处理动作
 */
__attribute__((target("general-regs-only")))
uint32_t flyos_port_svc_prepare(uintptr_t sp, uint32_t exc_return)
{
	extern void flyos_port_start_resume(void);
	static bool started;
	/* 默认模式不支持非特权任务；只有硬件建立的 MSP 启动现场可达此分支。 */
	if (started) {
		prv_task_exit_error();
	}
	if (exc_return != 0xFFFFFFF9U && exc_return != 0xFFFFFFE9U) {
		prv_task_exit_error();
	}
	uint32_t control = __get_CONTROL();
	if ((control & 1U) != 0U) {
		prv_task_exit_error();
	}
	if ((sp & 7U) != 0U) {
		prv_task_exit_error();
	}
	if (((const uint32_t *)sp)[6] != ((uintptr_t)flyos_port_start_resume & ~(uintptr_t)1U)) {
		prv_task_exit_error();
	}
	started = true;
	return 0U;
}

/**
 * @brief 处理 SVC 动作并返回待恢复现场
 */
uintptr_t flyos_port_svc_dispatch(uintptr_t saved_sp, uint32_t action)
{
	(void)saved_sp;
	if (action != 0U) {
		prv_task_exit_error();
	}
	return flyos_port_context_select();
}
#endif

/*===========================================================================*/
/* 调度器启动                                                                */
/*===========================================================================*/

/**
 * @brief 获取实际 CPU 时钟；使用方可覆盖此弱缺省实现
 */
FLYOS_WEAK uint32_t flyos_port_get_cpu_clock_hz(void)
{
	return FLYOS_CPU_CLOCK_HZ;
}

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
