# 快速接入

从已有板级工程接入，项目需提供启动文件、链接脚本、异常栈及稳定时钟。库本身不是完整板级示例。请在 CMake 工程中启用 C 和 ASM 两种语言。下面替换路径和已有 `firmware` 目标，`CMSIS_INCLUDE_DIR` 由板级工程提供。

## 构建接入

```cmake
set(FLYOS_PLATFORM s32k34x CACHE STRING "Target port")
set(FLYOS_FPU_ENABLE ON CACHE BOOL "FPU and hard ABI")
set(FLYOS_SAFETY_ENABLE OFF CACHE BOOL "Use the general kernel configuration")
set(FLYOS_PORT_CORE_HEADER project_device.h)
set(FLYOS_CONFIG_HEADER project_flyos_config.h)
add_subdirectory(path/to/flyos)

target_include_directories(flyos_kernel PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(flyos_kernel SYSTEM PRIVATE "${CMSIS_INCLUDE_DIR}")
target_link_libraries(firmware PRIVATE flyos_kernel)
```

在消费者的 `include/project_device.h` 中包含准确型号的官方 CMSIS 设备头；`include/project_flyos_config.h` 只放 C/汇编都能读取的宏，例如：

```c
#define FLYOS_TICK_RATE_HZ 1000
#define FLYOS_CPU_CLOCK_HZ 160000000U
#define FLYOS_PORT_NVIC_PRIORITY_BITS 4
#define FLYOS_PORT_PRIORITY_GROUPING 0
#define FLYOS_MAX_SYSCALL_PRIORITY 0x80
```

时钟和优先级只是接入示例，不是自动探测结果。所有消费者及链接库必须使用一致的 hard/soft ABI。配置头不得含未隔离的 C 声明，须沿用 CMake 选择的 FPU 和监督开关。此示例使用通用构型，开启监督时须先完成[板级监督接入](porting.zh-CN.md)。

## 向量与直接时钟

把 SVC、PendSV、SysTick 分别绑定到 `flyos_svc_handler`、`flyos_pendsv_handler`、`flyos_systick_handler`。库符号没有 `Handler` 后缀，也不是厂商弱缺省处理函数；启动文件不能另留一套处理程序。

`board_now_us()` 必须单调、在 32 位核心上读值一致、只用整数、不阻塞，并能在 SVC 和屏蔽中断期间读取。仅由 SysTick 递增的计数器不满足要求。`board_fault()` 不得依赖调度、日志或浮点寄存器。

## 最小周期应用

以下是可编译的应用翻译单元，板级函数由消费者提供。示例选择基础模式 `protection = NULL`，不启用 MPU 域隔离；栈大小仅为示例，任务、FPU 和异常预算需另行计算。

```c
#include "flyos.h"

extern void board_init(void);
extern uint64_t board_now_us(void);
extern void board_fault(flyos_fault_reason_t reason);
extern void control_step(void);

static _Alignas(FLYOS_STACK_ALIGNMENT) uint8_t idle_stack[1024];
static _Alignas(FLYOS_STACK_ALIGNMENT) uint8_t control_stack[2048];

/**
 * @brief 交给板级故障策略后永久停止，不依赖调度或日志。
 * @param[in] reason 故障类别，不承诺损坏现场可恢复。
 */
static _Noreturn void stop(flyos_fault_reason_t reason)
{
    board_fault(reason);
    for (;;) {
    }
}

/**
 * @brief 每次释放执行一次控制步骤，然后提交完成。
 * @param[in] param 未使用的任务上下文。
 */
static void control_task(void *param)
{
    (void)param;
    for (;;) {
        control_step();
        flyos_status_t status = flyos_task_wait_period();
        if (status != FLYOS_OK) {
            stop(FLYOS_FAULT_CONTEXT);
        }
    }
}

/**
 * @brief 在已有板级启动完成后创建静态周期任务。
 *
 * @return 成功启动后由内核接管，末尾的 0 仅用于可返回的移植环境。
 */
int main(void)
{
    board_init();
    const flyos_kernel_config_t kernel = {
        .idle_stack_buffer = idle_stack,
        .idle_stack_size = sizeof(idle_stack),
        .protection = NULL,
        .now_us = board_now_us,
        .fault = stop
    };
    if (!flyos_kernel_init(&kernel)) {
        stop(FLYOS_FAULT_CONTEXT);
    }
    const flyos_task_config_t control = {
        .name = "control",
        .proc = control_task,
        .stack_buffer = control_stack,
        .stack_size = sizeof(control_stack),
        .priority = 1U,
        .period_ticks = 5U,
        .phase_ticks = 0U,
        .deadline_ticks = 5U
    };
    flyos_task_t *task = flyos_task_create(&control);
    if (task == NULL) {
        stop(FLYOS_FAULT_CONTEXT);
    }
    if (!flyos_kernel_start()) {
        stop(FLYOS_FAULT_CONTEXT);
    }
    return 0;
}
```

默认 1 kHz 下，该任务周期和相对截止均为 5 ms。内核先释放首轮，再进入任务，因此首轮工作之前不要调用等待。真实 Cortex-M 调度成功后 `flyos_kernel_start()` 不返回。

局部描述在调用期间复制，栈、借用名称与参数资源必须保持到复位。禁止把当前正在执行的 MSP/PSP 存储交给清栈接口。使用保护模式前先完成[移植指南](porting.zh-CN.md)要求。
