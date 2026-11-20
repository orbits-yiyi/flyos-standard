# flyOS

flyOS 是面向 Cortex-M4/M7 的精简静态周期内核，提供固定优先级抢占、永久独立栈、统一相位释放与截止期诊断，并通过独立公开契约提供可选的 MPU 受限执行域。

## 核心能力

- 最多七个永久用户任务和一个 idle；优先级唯一，0 最高。
- 启动前冻结周期、相位和相对截止，使用统一单调微秒基准。
- 高优先级就绪任务可以抢占；本轮完成后等待严格更晚的释放点。
- 漏期跳过、不补跑历史实例；普通超期只记录，不停用任务。
- 不透明句柄、只读诊断副本、栈保护字和完整异常帧检查。
- 可选冻结 MPU 映射、独立非特权域栈及固定 SVC 进入/返回路径。
- STM32F4 与 S32K34x 保留真实独立 C/汇编端口，支持 FPU ON/hard ABI 与 OFF/soft ABI。

本线不提供堆、动态任务生命周期、时间片、任意延时、通知唤醒或内置 IPC。驱动和消息总线保持独立。

## 平台与验证状态

| CMake 选择 | 端口 | 启用时的 FPU | 保护模式 MPU 预算 |
| --- | --- | --- | --- |
| `stm32f4` | Cortex-M4 | fpv4-sp-d16 | 8 区 |
| `s32k34x` | Cortex-M7 | fpv5-sp-d16 | 16 区 |

需要 C11、CMake 3.20+、GNU Arm Embedded GCC/GNU 汇编及消费者提供的 CMSIS 设备头。库不自带板级启动、链接脚本、外设 SDK 或 CMSIS 包。应用包含 `flyos.h`，`port/flyos_port.h` 仅供内部协作。

## 代码结构

```text
kernel/flyos.c、flyos.h          静态任务、释放/选择/完成与诊断
port/flyos_port.c、flyos_port.h  共用帧、MPU/域状态与私有移植契约
port/stm32f4/flyos_port.c、.S    M4 寄存器装配与真实异常入口
port/s32k34x/flyos_port.c、.S    M7 寄存器装配与真实异常入口
docs/                           接入、架构与验证资料
```

内部函数分类并完整实现在公开定义之前。帧和 MPU 操作保留在共用端口内部，不增加源码文件或后端操作表。

## 当前限制

调度器提供固定释放计划，不提供 CPU 时间分区或 WCET 强制执行。高优先级任务不完成时可以饿死低优先级任务。MPU 启动检查只冻结、比对项目底图，不证明有效权限或 DMA 隔离。

**域退出截止窗口：** RETURN 先把域转为 IDLE，`flyos_domain_call()` 随后才进行最后一次 C 侧截止检查。若 owner 在两者之间被抢占，tick 不再监管这段等待。

## 许可与来源

原仓库地址：[Gitee](https://gitee.com/yangyang__zhang_admin/flyos-standard)、[GitHub](https://github.com/yiyiqiqi/flyos-standard)。
