# flyos

flyos 是面向 Cortex-M4/M7 的精简静态周期内核，提供固定优先级抢占、永久独立栈、统一相位释放与截止期诊断，并通过独立公开契约提供可选的 MPU 受限执行域。

## 核心能力

- 最多七个永久用户任务和一个 idle；优先级唯一，0 最高。
- 启动前冻结周期、相位和相对截止，使用统一单调微秒基准。
- 高优先级就绪任务可以抢占；本轮完成后等待严格更晚的释放点。
- 通用构型跳过重叠释放，记录超期和漏期。可选时限监督检查任务硬限、驻留预算和时钟进度。
- 不透明句柄、只读诊断副本、栈保护字和完整异常帧检查。
- 可选冻结 MPU 映射、独立非特权域栈及固定 SVC 进入/返回路径。
- STM32F4 与 S32K34x 保留真实独立 C/汇编端口，支持 FPU ON/hard ABI 与 OFF/soft ABI。

本线不提供堆、动态任务生命周期、时间片、任意延时、通知唤醒或内置 IPC。驱动和消息总线保持独立。

## 支持的平台

| CMake 选择 | 端口 | 启用时的 FPU | 保护模式 MPU 预算 |
| --- | --- | --- | --- |
| `stm32f4` | Cortex-M4 | fpv4-sp-d16 | 8 区 |
| `s32k34x` | Cortex-M7 | fpv5-sp-d16 | 16 区 |

需要 C11、CMake 3.20+、GNU Arm Embedded GCC/GNU 汇编及消费者提供的 CMSIS 设备头。库不自带板级启动、链接脚本、外设 SDK 或 CMSIS 包。应用包含 `flyos.h`，`port/flyos_port.h` 仅供内部协作。

## 接入与配置

在板级工程中用 `add_subdirectory()` 引入本仓库，链接 `flyos_kernel`。用 `FLYOS_PLATFORM` 选择端口，`FLYOS_PORT_CORE_HEADER` 指定设备头文件。完整示例见[快速接入](docs/quick-start.zh-CN.md)。

`FLYOS_SAFETY_ENABLE` 默认关闭。启用时要求 `s32k34x`、`FLYOS_FPU_ENABLE=ON` 和 1 kHz 节拍。板级工程需提供原始计数、快速比较、独立参考事件和故障出口。创建全部任务后配置每个任务的硬限，再启动调度。详见[移植指南](docs/porting.zh-CN.md)和[公开 API](docs/api-reference.zh-CN.md)。

## 代码结构

| 路径 | 职责 |
| --- | --- |
| [kernel/](kernel/) | 公开 API、静态任务、周期释放、抢占与诊断 |
| [safety/](safety/) | 调度器与监督模块的内部契约、可选时限监督和健康许可 |
| [port/](port/) | Cortex-M 异常帧、临界区、MPU 和受限域 |
| [port/stm32f4/](port/stm32f4/) 与 [port/s32k34x/](port/s32k34x/) | 设备能力检查、时钟钩子与异常入口汇编 |

[架构说明](docs/architecture.zh-CN.md)介绍任务和域的状态转换。[周期调度](docs/scheduling.zh-CN.md)说明释放时间、截止、重叠与诊断口径。

## 当前限制

调度器提供固定释放计划，不提供 CPU 时间分区或 WCET 强制执行。高优先级任务不完成时可以饿死低优先级任务。MPU 启动检查只冻结、比对项目底图，不证明有效权限或 DMA 隔离。

域的绝对截止持续到可信父任务在临界区内完成最后一次时钟检查并提交 IDLE。合法 RETURN 之后父任务仍可能被抢占，这段等待计入同一预算。

## 许可与来源

代码采用 [Apache License 2.0](LICENSE)。原仓库地址见 [Gitee](https://gitee.com/yangyang__zhang_admin/flyos-standard)、[GitHub](https://github.com/yiyiqiqi/flyos-standard)。
