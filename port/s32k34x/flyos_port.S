/**
 * @file flyos_port.S
 * @brief S32K34x Cortex-M7 的启动、SVC 与 PendSV 汇编入口。
 */

#include "flyos.h"

/* ================================================================================= */
/* 指令集、异常符号与帧布局 */
/* ================================================================================= */

    .syntax unified
    .cpu cortex-m7
#if FLYOS_FPU_ENABLE
    .fpu fpv5-sp-d16
#endif
    .thumb

    .extern flyos_context_switch
    .extern flyos_port_context_validate
    .extern flyos_port_context_save
    .extern flyos_port_context_select
    .extern flyos_port_svc_prepare
    .extern flyos_port_context_fault

    .global flyos_svc_handler
    .global flyos_pendsv_handler
    .global flyos_port_start_resume

    .equ FLYOS_SVC_START_SCHEDULER, 0xFF
    .equ SAVED_EXC_RETURN_OFFSET,  8 * 4  /* r4 至 r11 后的返回编码。 */
    .section .text.flyos_port,"ax",%progbits
    .align 2

/* ================================================================================= */
/* 首任务启动 */
/* ================================================================================= */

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
    /* 保留 BASEPRI，允许高于调度阈值的中断响应。 */
    cpsie i
    cpsie f
    dsb
    isb
    /* C 端口按续址验证 START 来源。成功时直接恢复首任务。 */
    svc FLYOS_SVC_START_SCHEDULER
flyos_port_start_resume:
    b flyos_port_context_fault
    .size flyos_port_start_first_task, .-flyos_port_start_first_task

/* ================================================================================= */
/* 固定 SVC 分派与现场恢复 */
/* ================================================================================= */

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
    /* 先核对帧边界、SVC 来源和任务阶段，避免提前触发惰性浮点保存。 */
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
    /* ENTER 保存父软件帧，RETURN 使用已保存的父 SP。 */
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

/* ================================================================================= */
/* PendSV 现场保存与任务切换 */
/* ================================================================================= */

/**
 * @brief 保存旧现场，选择并恢复任务。
 */
    .pushsection .text.flyos_pendsv_handler,"ax",%progbits
    .balign 4
    .type flyos_pendsv_handler, %function
    .thumb_func
flyos_pendsv_handler:
    /* 在 MSP 保存原屏蔽值，切换期间只收紧 BASEPRI。 */
    mrs r2, primask
    cpsid i
    mrs r1, basepri
    push {r1, r2}
    mov r0, #FLYOS_MAX_SYSCALL_PRIORITY
    msr basepri_max, r0
    dsb
    isb
    msr primask, r2

    /* 先验证旧 PSP 对应的硬件帧、浮点帧和软件保存区。 */
    mrs r0, psp
    mov r1, lr
    push {r0, lr}
    bl flyos_port_context_validate
    mov r2, r0
    pop {r0, lr}

#if FLYOS_FPU_ENABLE
    /* 仅扩展帧保存 S16-S31，同时完成挂起的低浮点寄存器保存。 */
    tst lr, #0x10
    it eq
    vstmdbeq r0!, {s16-s31}
#endif
    stmdb r0!, {r4-r11, lr}
    /* r2 是预检返回的可信 SP 保存位置。确认实际压入的 EXC_RETURN。 */
    cbz r2, 1f
    ldr r1, [r0, #SAVED_EXC_RETURN_OFFSET]
    cmp r1, lr
    bne flyos_port_frame_fault
    str r0, [r2]
    b 2f
1:
    bl flyos_port_context_save
2:

    /* 发布旧 SP 后才能切换当前任务。 */
    bl flyos_context_switch
    /* r0 直接传递已核对栈保护字的目标现场。 */
    bl flyos_port_context_select
    ldmia r0!, {r4-r11, lr}
#if FLYOS_FPU_ENABLE
    tst lr, #0x10
    it eq
    vldmiaeq r0!, {s16-s31}
#endif
    msr psp, r0
    isb

    /* 恢复进入 PendSV 前的屏蔽状态。 */
    pop {r1, r2}
    cpsid i
    msr basepri, r1
    dsb
    isb
    msr primask, r2

    /* 目标 EXC_RETURN 决定硬件恢复基本帧还是扩展帧。 */
    bx lr
    .size flyos_pendsv_handler, .-flyos_pendsv_handler
    .popsection

/* ================================================================================= */
/* 受限域固定调用点 */
/* ================================================================================= */

    .global flyos_port_domain_enter
    .global flyos_port_domain_enter_resume

/**
 * @brief 从固定 ENTER SVC 进入受限域。
 */
    .type flyos_port_domain_enter, %function
    .thumb_func
flyos_port_domain_enter:
    /* ENTER 续址须匹配 PREPARED 阶段，恢复父现场后才执行 bx lr。 */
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
    /* RETURN 使用可信父 SP，正常路径从父现场继续执行。 */
    svc 0xFD
flyos_port_domain_return_resume:
    b flyos_port_context_fault
    .size flyos_port_domain_return, .-flyos_port_domain_return

#if FLYOS_SAFETY_ENABLE

/* ================================================================================= */
/* 致命故障入口与首故障记录 */
/* ================================================================================= */

/* 禁止压栈或从候选帧取值。固定布局与台架的 bench_fault_t 一致。 */
.equ FAULT_CONTEXT,         1
.equ FAULT_FRAME,           2
.equ FAULT_HARDWARE,        32
.equ SYSTEM_VICTIM,         255
.equ SCB_CFSR_ADDRESS,      0xE000ED28
.equ SCB_HFSR_FROM_CFSR,    4
.equ FAULT_VICTIM_OFFSET,   4
.equ FAULT_IPSR_OFFSET,     8
.equ FAULT_MSP_OFFSET,      12
.equ FAULT_PSP_OFFSET,      16
.equ FAULT_LR_OFFSET,       20
.equ FAULT_CFSR_OFFSET,     24
.equ FAULT_HFSR_OFFSET,     28
.equ FAULT_PRIMASK_OFFSET,  32
.equ FAULT_SEALED_OFFSET,   36
.equ FAULT_RECORD_BYTES,    40

.section .bss.flyos_privileged,"aw",%nobits
.balign 8
.global flyos_first_fault
.type flyos_first_fault,%object
flyos_first_fault:
    .space FAULT_RECORD_BYTES
.size flyos_first_fault, .-flyos_first_fault

.section .text.flyos_fatal,"ax",%progbits
.macro ENTRY name
    .global \name
    .type \name,%function
    .thumb_func
\name:
    cpsid i
.endm

/* 上下文故障无法可靠归属到单个任务。 */
ENTRY flyos_port_context_fault
    movs r0, #FAULT_CONTEXT
    movs r1, #SYSTEM_VICTIM
    b flyos_monitor_trip
.size flyos_port_context_fault, .-flyos_port_context_fault

/* 保存或恢复失败时，直接走无栈故障入口。 */
ENTRY flyos_port_frame_fault
    movs r0, #FAULT_FRAME
    movs r1, #SYSTEM_VICTIM
    b flyos_monitor_trip
.size flyos_port_frame_fault, .-flyos_port_frame_fault

/* r0 为从零起算的内核故障枚举，首因记录保留零表示空闲。 */
ENTRY flyos_port_protection_fault
    adds r0, #1
    movs r1, #SYSTEM_VICTIM
    b flyos_monitor_trip
.size flyos_port_protection_fault, .-flyos_port_protection_fault

/* 硬件异常共享原因码，具体异常号由后续读出的 IPSR 给出。 */
ENTRY flyos_hardware_fatal
    movs r0, #FAULT_HARDWARE
    movs r1, #SYSTEM_VICTIM
    b flyos_monitor_trip
.size flyos_hardware_fatal, .-flyos_hardware_fatal

/* 单核且所有分支无返回。二次异常只执行幂等终止，不接续未发布的记录。 */
ENTRY flyos_monitor_trip
    b board_fatal_signal
.size flyos_monitor_trip, .-flyos_monitor_trip

/* r0 为首因，r1 为任务优先级或系统标记。已有首因时保留原记录。 */
ENTRY flyos_fault_capture
    ldr r2, =flyos_first_fault
    ldr r3, [r2]
    cmp r3, #0
    bne board_fatal_stop
    str r0, [r2]
    str r1, [r2, #FAULT_VICTIM_OFFSET]
    mrs r3, ipsr
    str r3, [r2, #FAULT_IPSR_OFFSET]
    mrs r3, msp
    str r3, [r2, #FAULT_MSP_OFFSET]
    mrs r3, psp
    str r3, [r2, #FAULT_PSP_OFFSET]
    str lr, [r2, #FAULT_LR_OFFSET]
    ldr r1, =SCB_CFSR_ADDRESS
    ldr r3, [r1]
    str r3, [r2, #FAULT_CFSR_OFFSET]
    ldr r3, [r1, #SCB_HFSR_FROM_CFSR]
    str r3, [r2, #FAULT_HFSR_OFFSET]
    mrs r3, primask
    str r3, [r2, #FAULT_PRIMASK_OFFSET]

    /* 全部诊断字写入后才发布封存标记。 */
    dmb
    movs r3, #1
    str r3, [r2, #FAULT_SEALED_OFFSET]
    dsb
    b board_fault_archive
.size flyos_fault_capture, .-flyos_fault_capture
#endif

    .section .note.GNU-stack,"",%progbits
    .end
