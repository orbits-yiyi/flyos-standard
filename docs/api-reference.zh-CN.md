# 公开 API 与调用上下文

`kernel/flyos.h` 定义公开接口。应用使用不透明句柄引用任务和域。

| 接口 | 生命周期与结果 |
| --- | --- |
| `flyos_kernel_init(config)` | 创建前仅一次；true 可继续装配，false 不得启动；不回滚已执行副作用 |
| `flyos_task_create(config)` | init 后、start 前；成功为句柄，失败 NULL，不发布任务槽 |
| `flyos_kernel_start()` | 至少一个用户任务后；false 拒绝启动，真实硬件成功不返回 |
| `flyos_task_wait_period()` | 完成本轮并等待更晚释放；OK 或 STATE |
| `flyos_task_current()` | 启动后当前 owner，之前 NULL；ISR 中表示被中断任务，不代表 ISR 身份 |
| `flyos_kernel_get_ticks()` | 把单调微秒经过量转成模 2^32 tick；启动前 0 |
| `flyos_task_get_period(task,out)` | 同一临界区读取本轮计划释放时刻、下一释放时刻和活动标志。首发前、idle 或调用无效时返回 false，保留输出 |
| `flyos_task_get_timing(task,out)` | 内核启动后在短临界区复制单任务周期统计，不读取任务栈。未首发的周期任务返回全零统计。启动前、idle、非法句柄、空输出或非法上下文返回 false，保留输出 |
| `flyos_task_get_info(task,out)` | 锁内检查父任务栈两端保护字并复制元数据，锁外估算栈水位。失败时保留输出 |
| `flyos_domain_bind(config,out)` | 启动后当前可信 owner 仅一次；OK/INVALID/STATE；失败不改输出 |
| `flyos_domain_call(domain,id,deadline_us)` | 对应 owner/冻结 ID；接纳前过期为 TIMEOUT，正常完成为 OK；非法身份/阶段或观察到已接纳调用过期则走故障策略 |

## 调用上下文矩阵

| 接口 | 特权线程 | 已有中断屏蔽 | 合法 ISR |
| --- | --- | --- | --- |
| init、start、wait_period、domain_bind、domain_call | 必需 | PRIMASK、BASEPRI、FAULTMASK、软件临界区深度全部为 0 | 不允许 |
| task_create、task_get_info、task_get_period、task_get_timing | 必需 | 允许。create 仅限启动前，get_period 和 get_timing 仅限启动后 | 不允许 |
| task_current、get_ticks | 允许 | 允许 | 仅外部 IRQ、SysTick 或 PendSV，分组匹配且紧迫性不高于内核调用阈值 |

非特权线程不能调用这些 API。NMI、故障、SVC 和高于 BASEPRI 阈值的高紧迫 IRQ 不属于合法调用方。`task_current`、`get_ticks` 会进入端口临界区，非法上下文直接停止，不返回可恢复错误。`task_get_info`、`task_get_period` 和 `task_get_timing` 先检查特权线程上下文，拒绝时返回 false。其他接口按契约拒绝，domain_call 非法使用为保护故障。

## 所有权与时间

内核/任务描述先复制，再填充交付的栈；名称、参数借用至复位。禁止把当前执行栈当作新栈交付。域 bind 冻结入口/区域表，映射存储和域栈仍须永久有效。应用共享可变数据需自行提供有界同步，句柄不提供互斥。

`flyos_task_wait_period()` 是阻塞调度边界，不是延时或通知等待。首轮先释放再进入入口。普通截止相等算按时，到下一释放点仍未完成的重叠释放跳过，见[周期调度](scheduling.zh-CN.md)。

`flyos_task_get_timing()` 与 `flyos_task_get_info()` 的 `timing` 采用同一份 `flyos_task_timing_t` 定义，包含计划释放与截止时刻、最大启动延迟、释放、完成、超期和漏释放计数。只需统计时优先使用前者。后者另行检查栈保护字并在锁外估算栈水位，扫描期间允许抢占。

## 可恢复结果与故障

结果为 OK=0、INVALID=-1、STATE=-2、TIMEOUT=-3，没有可恢复的栈损坏返回值。CONTEXT、FRAME、DOMAIN、TIMEOUT、MPU、CLOCK 故障关闭可屏蔽中断，调用项目策略，策略返回后仍停止；通用出口不自动切应急栈。

SysTick 扫描 PREPARED、ACTIVE 和 RETURNING。可信 owner 在调度临界区内执行最后一次截止检查并提交 IDLE。
