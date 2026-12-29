# 移植与板级接入

## 构建与启动边界

选择一套真实 C/汇编：`stm32f4` 为 M4/fpv4-sp-d16，`s32k34x` 为 M7/fpv5-sp-d16。提供准确 CMSIS 头，报告对应核心、NVIC 位宽和 MPU；FPU ON 还要求设备有 FPU。保护模式核对实际 MPU TYPE 为 8/16 区，不能由系列名称推断准确能力。

板级负责复位/ECC/数据初始化、链接放置、MSP、时钟、向量、故障和外设。SVC/PendSV/SysTick 连接库的三个入口。库不依赖 RTD/HAL/SDK 运行时；init 后不能由其他组件重配这些异常优先级或 SysTick。

先建立直接时钟和永久资源，再 kernel_init、创建全部任务、按需封存向量/保护，最后 start。init 关闭 SysTick；START 会把 MSP 重置为向量表初始值，丢弃启动 C 调用链，不支持不一致的 VTOR/MSP 或临时拼接的主栈。真实硬件启动成功不返回。

## 时钟、中断与浮点

Cortex-M 共用端口在启动检查时用同一次核心时钟读数校验并装载 SysTick 重载值。START SVC 在采样调度基准后启动计数器。idle 任务执行 DSB、WFI 等待中断。板级休眠配置应允许 SysTick 按周期唤醒，直接微秒时钟在 idle 期间仍须推进。

核心频率必须是节拍频率的整数倍，每拍须有 2～16777216 个核心时钟周期。重载值为每拍周期数减 1，合法范围为 1～0xFFFFFF。只有计数从 1 递减至 0 才产生周期请求。无效频率会在预装前拒绝启动。集成方还需证明当前工作负载下能按时服务节拍。参见 [Arm Cortex-M7 §4.4.2](https://documentation-service.arm.com/static/61efd6602dd99944d051417b#page=265) 与 [STM32 Cortex-M4 编程手册](https://www.st.com/resource/en/programming_manual/pm0214-stm32-cortexm4-mcus-and-mpus-programming-manual-stmicroelectronics.pdf#page=248)。

`now_us` 必须单调、不阻塞、在 32 位 CPU 上读值一致且只用整数。SVC 和屏蔽窗口都会调用它，不能等待低优先级 IRQ、重试被抢占写者持有的序列锁，或依赖 SysTick 推进。弱时钟钩子只报告配置频率，不测量真实时钟。

时钟回调由内核持有。移植层的域期限和扫描使用私有 `flyos_clock_sample()`，与任务调度共享最近一次有效读数。线程和 SysTick 持有调度临界区，PendSV 已抬高 BASEPRI，SVC 使用最高抢占优先级。禁止从时钟回调、高紧迫 IRQ 或故障处理重入采样。已有绑定域时，SysTick 在域扫描和周期结算时各采样一次。相同微秒值合法，时钟停走、慢偏和两次采样之间已经恢复的倒退需独立检测。

已实现优先级位全部用于抢占。SVC 取最高可配置优先级，PendSV 取最低优先级。SysTick 默认取最低优先级，启用 `FLYOS_TICK_AT_SYSCALL_PRIORITY` 后取系统调用门限。若初始化后又改写优先级，运行期核查会触发 CONTEXT。BASEPRI 临界区保留更强外层屏蔽和 PRIMASK。高于调用阈值的 IRQ 可以运行，但不能调用内核或改元数据。

CMake 统一选择 FPU 调用约定和现场保存方式。配置头须沿用 `FLYOS_FPU_ENABLE`，取消或反向定义会使 C 与预处理汇编编译失败。开启时使用 hard ABI，可信任务默认允许基本帧或扩展帧，域每次从清零的固定扩展帧开始。关闭时使用 soft ABI 并拒绝扩展帧。

`FLYOS_TICK_AT_SYSCALL_PRIORITY` 与 `FLYOS_FIXED_FP_FRAME` 可分别在配置头中启用。后者要求 FPU，可信任务只接受扩展帧，基本帧触发 FRAME。两项均默认关闭。

时钟/故障回调及相关异常路径不得使用 FP。硬件首次压栈及使用 FP 的嵌套异常可能早于端口校验，因此保证限定为端口自己的 FP 保存指令先校验。真实 lazy stacking 和 IRQ 嵌套须实板验收。

## 可选时限监督

在引入库之前设置 `FLYOS_SAFETY_ENABLE=ON`，同时选择 `FLYOS_PLATFORM=s32k34x`、`FLYOS_FPU_ENABLE=ON`，保持 `FLYOS_TICK_RATE_HZ=1000`。完成所有任务创建后调用 `flyos_safety_configure()` 或 `flyos_safety_configure_policy()`，成功后才能启动。详见[公开 API](api-reference.zh-CN.md)。

板级适配需要提供以下符号和中断连接。计时契约见 [flyos_port.h](../port/flyos_port.h)，无栈故障入口见 [S32K34x 汇编](../port/s32k34x/flyos_port.S)。

- 实现 `flyos_monitor_counter()`，返回持续运行的原始微秒计数低 32 位。实现 `flyos_monitor_arm()`，两路监督事件均成功装载后返回 true。
- 快速比较中断按 `flyos_monitor_interval()` 给出的微秒间隔调用 `flyos_monitor_poll()`。独立参考中断每拍调用 `flyos_monitor_reference()`，参数为参考计数器当前读数。中断须能在调度临界区内推进。
- 实现无栈故障出口 `board_fatal_signal`、`board_fatal_stop` 和 `board_fault_archive`。首因入口用 r0 传原因、r1 传任务槽或系统标记。板级先执行安全动作，保留这两个寄存器并跳转到 `flyos_fault_capture`。记录封存后进入归档路径，重复故障直接停机。各出口均不得返回。

## 基础与保护模式

基础模式 `protection = NULL`，任务栈可省略 guard，不提供 MPU 隔离；编译期设备能力要求仍然适用。

保护模式需要直接时钟、永久对齐 guard、项目底图及 ready 回调。通用端口与主机替身在保护模式下要求 `fault` 回调。S32K34x 监督目标通过汇编直接进入 `flyos_monitor_trip` 和板级首故障记录，`fault` 可省略，传入时也跳过该回调。

把 `.bss.flyos_privileged` 放入链接受控、非特权不可访问的区域。所有可信父栈、MSP、内核元数据与异常/故障代码必须不依赖当前运行窗口即可访问。禁止把当前启动 MSP/PSP 的实际执行存储交给清栈接口。

工程可通过 `FLYOS_MAX_DOMAINS`、`FLYOS_MAX_DOMAIN_ENTRIES`、`FLYOS_MAX_DOMAIN_REGIONS` 指定静态域数、每域入口数和每域映射区数。默认容量分别为 7、8、4；内核与端口须使用同一份编译配置。

域运行槽为独占连续预算，位于最高 guard 槽下方，seal 时必须禁用。要求 MPU 启用、PRIVDEFENA 关闭；切换不关闭整套 MPU。单槽按 RNR→RASR=0→RBAR→RASR 更新，前后屏障并使用短 PRIMASK 窗口。

**ready 是板级有效权限校验。** 不仅核对几何，还要核对全部重叠区：高号区域优先，高号静态 RW/可执行区可以覆盖低号域 RO/XN 窗口。guard 必须保持最高相关限制。逐个活动映射检查向量、共享代码、SVC 续址、私有元数据、允许/禁止集合以及 MSP/故障可达性。底图比对不能证明这些性质。

入口使用真实 Thumb 地址。executable 表只授权来源，不创建映射。域入口、公共跳板/RETURN 及代码/常量依赖必须具有实际非特权权限。不同域动态窗口保守拒绝重叠，包括只读代码；共享代码使用静态映射。RW 必须 XN，普通允许内存不得包括设备、PPB、可信栈或元数据。

域栈可只在其运行窗口内可访问。ENTER 先装可信映射再清建帧；恢复先装目标映射再读其完整帧，校验通过后才恢复 CONTROL/SP。运行窗口固定普通非缓存/可共享属性，端口不执行 D-cache clean/invalidate；板级须保证别名属性兼容和必要缓存维护。CPU MPU 不限制 DMA/XRDC 主设备。

## 故障与栈预算

通用故障函数关可屏蔽 IRQ，在当前栈调用策略，策略返回仍停止；它不切应急栈。访问损坏帧之前，应由目标故障入口建立安全应急 MSP。256 字节只是格式下限，不是最坏栈证明；MSP/PSP 预算要包含调用、FP、异常嵌套、C 校验和故障前缀。
