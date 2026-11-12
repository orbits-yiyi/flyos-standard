/**
 * @file flyos_port_asm.s
 * @brief FlyOS ARM Cortex-M7 汇编移植层（S32K34x）
 * @version 1.0.0
 * @platform S32K34x (ARM Cortex-M7)
 * @author  yiyi
 * @date    2025-12-25
 * @details 概述
 * 主要实现移植层的汇编代码：
 *      - SVC处理器用于启动调度器及分发固定执行域入口
 *      - PendSV处理器用于上下文切换
 *      - PSP读写前通过端口钩子验证完整异常现场
 */

#include "../flyos_port_config.h"

/*---------------------------------------------------------------------------*/
/* 汇编器指令：指定汇编语法，目标处理器架构及使用Thumb指令集                     */
/*---------------------------------------------------------------------------*/
    .syntax unified
    .arch armv7e-m
    .fpu fpv5-sp-d16
    .thumb

/*---------------------------------------------------------------------------*/
/* 外部符号声明：声明汇编外部使用的函数/变量                                    */
/*---------------------------------------------------------------------------*/
    .extern flyos_context_switch
    .extern flyos_port_context_validate
    .extern flyos_port_context_save
    .extern flyos_port_context_select
    .extern flyos_port_svc_prepare
    .extern flyos_port_svc_dispatch
    .extern prv_task_exit_error

/*---------------------------------------------------------------------------*/
/* 全局符号声明：将当前文件中定义的函数/变量进行全局声明                         */
/*---------------------------------------------------------------------------*/
    .global flyos_svc_handler
    .global flyos_pendsv_handler
    .global flyos_port_start_resume

/*---------------------------------------------------------------------------*/
/* 常量定义                                                                  */
/*---------------------------------------------------------------------------*/
    .equ FLYOS_SVC_START_SCHEDULER, 0xFF

/*---------------------------------------------------------------------------*/
/* 首任务启动 - 独立汇编入口切换MSP，避免破坏C函数栈帧                          */
/*---------------------------------------------------------------------------*/
    .global flyos_port_start_first_task
    .type flyos_port_start_first_task, %function
    .thumb_func
flyos_port_start_first_task:
    ldr r0, =0xE000ED08
    ldr r0, [r0]
    ldr r0, [r0]
    msr msp, r0
    mov r0, #0
    msr control, r0
    isb
    /* 保留BASEPRI屏蔽，PSP安装前仅允许最高优先级SVC启动任务。 */
    cpsie i
    cpsie f
    dsb
    isb
    svc FLYOS_SVC_START_SCHEDULER
flyos_port_start_resume:
    b prv_task_exit_error
    .size flyos_port_start_first_task, .-flyos_port_start_first_task

/*---------------------------------------------------------------------------*/
/* SVC处理器 - 验证调用现场，启动任务或分发固定执行域入口                        */
/*---------------------------------------------------------------------------*/

    .type flyos_svc_handler, %function
    .thumb_func
flyos_svc_handler:
    /* 确定硬件异常帧使用MSP还是PSP，暂不解引用现场。 */
    tst lr, #4
    ite eq
    mrseq r0, msp
    mrsne r0, psp
    mov r1, lr
    push {r0, lr}
    /* 验证器只用整数寄存器；检查 SP、帧、PC 后才读取 SVC 指令。 */
    bl flyos_port_svc_prepare
    mov r2, r0
    pop {r0, lr}

#if FLYOS_FPU_ENABLE
    /* 改变 PSP 前完成惰性保存；prepare 已证明整个扩展硬件帧有效。 */
    tst lr, #0x10
    it eq
    vmrseq r3, fpscr
#endif
    /* action=1 时保存当前 PSP；其他 action 由分发钩子选择恢复现场。 */
    cmp r2, #1
    bne SVC_Dispatch
#if FLYOS_FPU_ENABLE
    tst lr, #0x10
    it eq
    vstmdbeq r0!, {s16-s31}
#endif
    /* 仅在 prepare 已验证保存范围后写入软件现场。 */
    stmdb r0!, {r4-r11, lr}
SVC_Dispatch:
    mov r1, r2
    push {r2, lr}
    bl flyos_port_svc_dispatch
    pop {r2, lr}

    /* dispatch 已验证 saved_sp 并安装目标权限。 */
    ldmia r0!, {r4-r11, lr}
#if FLYOS_FPU_ENABLE
    tst lr, #0x10
    it eq
    vldmiaeq r0!, {s16-s31}
#endif
    msr psp, r0
    isb
    /* 首任务现场安装完成后才解除启动期的BASEPRI屏蔽。 */
    cmp r2, #0
    bne SVC_Return
    mov r0, #0
    msr basepri, r0
    dsb
    isb
SVC_Return:
    bx lr
    .size flyos_svc_handler, .-flyos_svc_handler

/*---------------------------------------------------------------------------*/
/* PendSV处理器 - 验证并保存旧现场，选择任务后恢复已验证的新现场                 */
/*---------------------------------------------------------------------------*/

    .type flyos_pendsv_handler, %function
    .thumb_func
flyos_pendsv_handler:
    /* 保留外层屏蔽状态；只抬高较弱的 BASEPRI。 */
    mrs r2, primask
    cpsid i
    mrs r1, basepri
    push {r1, r2}
    mov r0, #configMAX_SYSCALL_INTERRUPT_PRIORITY
    cmp r1, #0
    beq Port_RaiseMask
    cmp r1, r0
    bls Port_MaskReady
Port_RaiseMask:
    msr basepri, r0
Port_MaskReady:
    dsb
    isb
    msr primask, r2

    /* 取得旧PSP，先验证硬件帧、惰性FPU帧和软件保存区的完整范围。 */
    mrs r0, psp
    mov r1, lr
    push {r0, lr}
    /* 验证所有将被硬件、惰性 FP 和软件保存使用的字节，禁止先压栈。 */
    bl flyos_port_context_validate
    pop {r0, lr}

#if FLYOS_FPU_ENABLE
    tst lr, #0x10
    it eq
    vstmdbeq r0!, {s16-s31}
#endif
    stmdb r0!, {r4-r11, lr}
    bl flyos_port_context_save

    /* C调度器只选择任务；端口钩子负责现场身份、地址和内存权限。 */
    bl flyos_context_switch
    bl flyos_port_context_select
    /* select 在任何软件帧读取前验证地址、EXC_RETURN 与完整硬件帧。 */
    ldmia r0!, {r4-r11, lr}
#if FLYOS_FPU_ENABLE
    tst lr, #0x10
    it eq
    vldmiaeq r0!, {s16-s31}
#endif
    msr psp, r0
    isb

    /* 恢复进入PendSV前的屏蔽状态，不放宽外层更严格的约束。 */
    pop {r1, r2}
    cpsid i
    msr basepri, r1
    dsb
    isb
    msr primask, r2

    /* 返回新任务，由硬件恢复R0-R3、R12、LR、PC和xPSR。 */
    bx lr
    .size flyos_pendsv_handler, .-flyos_pendsv_handler

    .section .note.GNU-stack,"",%progbits
    .end
