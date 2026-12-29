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

## 可选时限监督

`FLYOS_SAFETY_ENABLE=ON` 时增加以下接口。先完成所有任务创建，再选一种配置方式冻结硬限和策略。冻结成功后禁止新增任务，配置失败可以修正后重试。

| 接口 | 生命周期与结果 |
| --- | --- |
| `flyos_safety_default_policy()` | 返回 1 kHz 默认策略副本。各槽驻留预算为 0，默认禁止降级 |
| `flyos_safety_configure(limits, count)` | 按默认策略配置硬限。每个用户任务恰好一项，成功返回 true |
| `flyos_safety_configure_policy(limits, count, policy)` | 同时校验硬限、驻留预算、降级范围和监督窗口，整表通过后返回 true |
| `flyos_safety_get_health(out)` | 启动后读取完成进度、最小余量及隔离位图，失败保留输出。快照仅供诊断 |
| `flyos_domain_call_isolated(domain, id, deadline_us)` | 仅允许单个私有读写窗口。完成返回 OK，接纳前预算不足或可恢复超时返回 TIMEOUT，已封锁或窗口数不符返回 STATE |
| `flyos_safety_accept_isolation(mask)` | 可信管理线程经外部批准后确认当前完整隔离集合。首次有效确认返回 true，消费既往进度，隔离仍生效 |
| `flyos_safety_take_lease(output_sequence, produced_at_us)` | 输出序号须严格递增，时间戳取原始微秒计数低 32 位。通过时消费一次进度并返回 true，拒绝时返回 false，驻留预算耗尽触发故障 |

硬限从计划释放时刻起算，必须大于零且不超过相对截止。完成时刻必须严格早于硬限。隔离调用在可信父帧保存并获准恢复前超时会终止通道。获准恢复后超时会丢弃本次结果并封锁该域。只有返回 OK 且结果通过内容校验后才能提交输出。

## 调用上下文矩阵

| 接口 | 特权线程 | 已有中断屏蔽 | 合法 ISR |
| --- | --- | --- | --- |
| init、start、wait_period、domain_bind、domain_call | 必需 | PRIMASK、BASEPRI、FAULTMASK、软件临界区深度全部为 0 | 不允许 |
| task_create、task_get_info、task_get_period、task_get_timing | 必需 | 允许。create 仅限启动前，get_period 和 get_timing 仅限启动后 | 不允许 |
| task_current、get_ticks | 允许 | 允许 | 仅外部 IRQ、SysTick 或 PendSV，分组匹配且紧迫性不高于内核调用阈值 |
| safety_configure、safety_configure_policy、safety_accept_isolation、domain_call_isolated | 必需 | 要求调度可运行，与 start 的屏蔽条件相同 | 不允许 |
| safety_get_health | 必需 | 允许 | 不允许 |

`flyos_safety_default_policy()` 只构造策略副本。`flyos_safety_take_lease()` 由可信服务路径调用，调用方须从申请许可到完成服务或放弃许可期间屏蔽所有能修改监督状态的中断。

非特权线程不能调用这些 API。NMI、故障、SVC 和高于 BASEPRI 阈值的高紧迫 IRQ 不属于合法调用方。`task_current`、`get_ticks` 会进入端口临界区，非法上下文直接停止，不返回可恢复错误。`task_get_info`、`task_get_period` 和 `task_get_timing` 先检查特权线程上下文，拒绝时返回 false。其他接口按契约拒绝，domain_call 非法使用为保护故障。

## 所有权与时间

内核/任务描述先复制，再填充交付的栈；名称、参数借用至复位。禁止把当前执行栈当作新栈交付。域 bind 冻结入口/区域表，映射存储和域栈仍须永久有效。应用共享可变数据需自行提供有界同步，句柄不提供互斥。

`flyos_task_wait_period()` 是阻塞调度边界，不是延时或通知等待。首轮先释放再进入入口。通用构型在截止时刻完成算按时，到下一释放点仍未完成时跳过重叠释放，见[周期调度](scheduling.zh-CN.md)。

`flyos_task_get_timing()` 与 `flyos_task_get_info()` 的 `timing` 采用同一份 `flyos_task_timing_t` 定义，包含计划释放与截止时刻、最大启动延迟、释放、完成、超期和漏释放计数。只需统计时优先使用前者。后者另行检查栈保护字并在锁外估算栈水位，扫描期间允许抢占。

## 可恢复结果与故障

结果为 OK=0、INVALID=-1、STATE=-2、TIMEOUT=-3，没有可恢复的栈损坏返回值。通用构型发生致命故障时关闭可屏蔽中断，调用已配置的故障回调并停机。监督目标通过汇编入口交给板级终止路径，见[移植指南](porting.zh-CN.md)。

故障原因按实际失败的检查分类。以下几类均不可恢复，原有可恢复 API 的返回规则保持不变。

| 原因 | 对应检查 |
| --- | --- |
| CONTEXT | 必须停止的非法调用环境、异常来源或调度阶段，临界区嵌套失配，缺少当前任务或没有可选任务，任务入口意外返回，START 或域 RETURN 出现不应执行的续址 |
| FRAME | 任务栈保护字、栈空间、硬件或软件保存帧校验失败，包括已接纳 ENTER 后的父任务保存帧 |
| DOMAIN | 域身份、操作阶段、入口或父现场归属不符 |
| TIMEOUT | 普通域调用在接纳后到期，或隔离调用在获准恢复前到期 |
| MPU | 运行期保护底图或更新槽位的条件失效 |
| CLOCK | 调度或域检查采样低于上一次有效读数，或绝对计划加法溢出 |

集成时应同步更新依赖原因码的诊断规则。枚举数值保持不变。端口 C 与汇编使用相同版本并一并重编，避免混用旧的私有故障入口。

普通域调用期间，SysTick 扫描 PREPARED、ACTIVE 和 RETURNING。可信 owner 在调度临界区内执行最后一次截止检查并提交 IDLE。即便域接纳时已过期，仍先校验时钟。有效读数才可用于返回 TIMEOUT，并保留为下一次比较的基准。
