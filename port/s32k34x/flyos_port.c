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

/* ================================================================================= */
/* 平台能力与参数校验 */
/* ================================================================================= */

#if __CORTEX_M != 7U
#error "s32k34x requires its Cortex-M7 CMSIS device header"
#endif

#if __NVIC_PRIO_BITS != FLYOS_PORT_NVIC_PRIORITY_BITS
#error "Configured priority width does not match the CMSIS device"
#endif

#if FLYOS_FPU_ENABLE && (!defined(__FPU_PRESENT) || __FPU_PRESENT != 1)
#error "FLYOS_FPU_ENABLE requires an FPU-capable device"
#endif

/* 固定时钟板可在编译时指定频率，运行时切换时钟的板卡应覆盖下方弱函数。 */
#ifndef FLYOS_CPU_CLOCK_HZ
#define FLYOS_CPU_CLOCK_HZ 160000000U
#endif

/**
 * @brief 提供计算 SysTick 重载值所需的时钟频率。
 *
 * @return 编译时配置的 CPU 频率，单位为 Hz。
 */
__attribute__((weak)) uint32_t flyos_port_get_cpu_clock_hz(void)
{
    return FLYOS_CPU_CLOCK_HZ;
}
