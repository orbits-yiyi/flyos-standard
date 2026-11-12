# S32K34x 端口说明

本目录保存 `flyos-standard` 的 S32K34x Cortex-M7 通用移植层。

该端口用于 S32K342/S32K344 同类工程。RTOS 移植层只处理通用 Cortex-M7 异常入口、上下文切换和系统滴答；具体工程仍然负责提供对应芯片的 SDK 目标、生成头文件、链接脚本、启动代码和调试器设备配置。

默认端口提供特权任务上下文和普通静态 Idle 栈。设置 `FLYOS_PORT_CONTEXT_HOOKS=1` 后，使用方须实现 `flyos_port_get_idle_stack()` 及 `flyos_port_context_validate/save/select()`、`flyos_port_svc_prepare/dispatch()`；接口声明和现场约定见 `../flyos_port.h`。Idle 栈必须具有静态寿命、满足端口对齐要求，并至少提供 `FLYOS_IDLE_STACK_SIZE` 字节的可用空间。

自定义栈保护区、MPU 布局、执行域权限和固定任务创建策略由使用方负责。通用内核不计算保护区前缀，不限制任务只能在启动前创建，也不依赖具体项目头文件。`validate/prepare` 及其调用链必须仅使用整数寄存器；先验证现场范围，再进行保存或恢复。
