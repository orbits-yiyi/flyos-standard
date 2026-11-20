/**
 * @file flyos_port.S
 * @brief S32K34x Cortex-M7 的启动、SVC 与 PendSV 汇编入口。
 */

#include "flyos.h"

/*===========================================================================
 * 目标架构与指令集
 *===========================================================================*/
    .syntax unified
    .cpu cortex-m7
#if FLYOS_FPU_ENABLE
    .fpu fpv5-sp-d16
#endif
    .thumb

/*===========================================================================
 * 外部符号声明
 *===========================================================================*/
    .extern flyos_context_switch
    .extern flyos_port_context_validate
    .extern flyos_port_context_save
    .extern flyos_port_context_select
    .extern flyos_port_svc_prepare
    .extern flyos_port_fault

/*===========================================================================
 * 全局符号声明
 *===========================================================================*/
    .global flyos_svc_handler
    .global flyos_pendsv_handler
    .global flyos_port_start_resume

/*===========================================================================
 * 异常常量与代码段
 *===========================================================================*/
    .equ FLYOS_SVC_START_SCHEDULER, 0xFF
    .section .text.flyos_port,"ax",%progbits
    .align 2

/*===========================================================================
 * 首任务启动
 *===========================================================================*/
    .global flyos_port_start_first_task
/**
 * @brief 重建 MSP 并执行固定 START SVC。
 */
    .type flyos_port_start_first_task, %function
    .thumb_func
flyos_port_start_first_task:
    /* 重建 MSP 后不再返回启动 C 调用链。 */
    ldr r0, =0xE000ED08
    ldr r0, [r0]
    ldr r0, [r0]
    msr msp, r0
    mov r0, #0
    msr control, r0
    isb
    /* 保留 BASEPRI 屏蔽；调度异常暂不运行，高于阈值的 IRQ 仍可响应。 */
    cpsie i
    cpsie f
    dsb
    isb
    /* 唯一 START 调用点；续址用于 C 端口验证来源，正常路径异常返回到首任务而非此处。 */
    svc FLYOS_SVC_START_SCHEDULER
flyos_port_start_resume:
    b flyos_port_fault
    .size flyos_port_start_first_task, .-flyos_port_start_first_task

/*===========================================================================
 * 固定 SVC 分派与现场恢复
 *===========================================================================*/

/**
 * @brief 校验并分派 SVC，恢复目标现场。
 */
    .type flyos_svc_handler, %function
    .thumb_func
flyos_svc_handler:
    /* 保留硬件帧地址和 EXC_RETURN，校验前不读取候选栈。 */
    tst lr, #4
    ite eq
    mrseq r0, msp
    mrsne r0, psp
    mov r1, lr
    push {r0, lr}
    /* 先验证整数范围、真实SVC和可信owner/阶段；不触发惰性FP。 */
    bl flyos_port_svc_prepare
    mov r2, r0
    pop {r0, lr}
    push {r2, lr}

    /* 更换 PSP 或映射前，完成旧帧的低 FP 惰性保存。 */
#if FLYOS_FPU_ENABLE
    tst lr, #0x10
    it eq
    vmrseq r3, fpscr
#endif
    cmp r2, #1
    bne Port_SvcNoSave
    /* 仅 ENTER 保存父软件帧；RETURN 只取可信父 SP。 */
#if FLYOS_FPU_ENABLE
    tst lr, #0x10
    it eq
    vstmdbeq r0!, {s16-s31}
#endif
    stmdb r0!, {r4-r11, lr}
    b Port_SvcDispatch
Port_SvcNoSave:
    movs r0, #0
Port_SvcDispatch:
    ldr r1, [sp]
    bl flyos_port_svc_dispatch
    pop {r2, lr}

    /* 目标帧和 MPU/CONTROL 就绪后再恢复寄存器。 */
    ldmia r0!, {r4-r11, lr}
#if FLYOS_FPU_ENABLE
    tst lr, #0x10
    it eq
    vldmiaeq r0!, {s16-s31}
#endif
    msr psp, r0
    isb
    /* 目标现场就绪后解除启动/域调用专用 BASEPRI 屏蔽。 */
    mov r0, #0
    msr basepri, r0
    dsb
    isb
    bx lr
    .size flyos_svc_handler, .-flyos_svc_handler

/*===========================================================================
 * PendSV 现场保存与任务切换
 *===========================================================================*/

/**
 * @brief 保存旧现场，选择并恢复任务。
 */
    .type flyos_pendsv_handler, %function
    .thumb_func
flyos_pendsv_handler:
    /* 在 MSP 保存原屏蔽值，切换后原样恢复。 */
    /* 保留外层屏蔽状态；只抬高较弱的 BASEPRI。 */
    mrs r2, primask
    cpsid i
    mrs r1, basepri
    push {r1, r2}
    mov r0, #FLYOS_MAX_SYSCALL_PRIORITY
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
    bl flyos_port_context_validate
    pop {r0, lr}

#if FLYOS_FPU_ENABLE
    /* 旧帧完整范围已验证；仅扩展现场保存 S16-S31，指令同时完成可能挂起的低 FP 保存。 */
    tst lr, #0x10
    it eq
    vstmdbeq r0!, {s16-s31}
#endif
    stmdb r0!, {r4-r11, lr}
    bl flyos_port_context_save

    /* 先保存旧 SP，再切换 owner。 */
    bl flyos_context_switch
    bl flyos_port_context_select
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

    /* 使用目标 EXC_RETURN 触发异常返回，由硬件恢复目标基本/条件扩展现场；此处不跳转到用户提供的函数指针。 */
    bx lr
    .size flyos_pendsv_handler, .-flyos_pendsv_handler

/*===========================================================================
 * 受限域固定调用点
 *===========================================================================*/
    .global flyos_port_domain_enter
    .global flyos_port_domain_enter_resume
/**
 * @brief 从固定 ENTER SVC 进入受限域。
 */
    .type flyos_port_domain_enter, %function
    .thumb_func
flyos_port_domain_enter:
    /* 特权父任务调用；唯一固定续址必须与 PREPARED 阶段同时匹配，恢复父现场后才执行 bx lr。 */
    svc 0xFE
flyos_port_domain_enter_resume:
    bx lr
    .size flyos_port_domain_enter, .-flyos_port_domain_enter

    .global flyos_port_domain_return
    .global flyos_port_domain_return_resume
/**
 * @brief 从固定 RETURN SVC 恢复可信父现场。
 */
    .type flyos_port_domain_return, %function
    .thumb_func
flyos_port_domain_return:
    /* 非特权域仅能从固定位置请求返回；异常路径改用冻结父 SP，正常执行不会到达下面的故障分支。 */
    svc 0xFD
flyos_port_domain_return_resume:
    b flyos_port_fault
    .size flyos_port_domain_return, .-flyos_port_domain_return

    .section .note.GNU-stack,"",%progbits
    .end
