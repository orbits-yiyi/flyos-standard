# ============================================================================
# FlyOS 内核 - 根 CMake 配置
# ============================================================================
# 独立构建和父工程接入共用同一内核；项目通过配置头、CMSIS 设备头和 include 路径提供装配信息。
# 每次只选择一套 C/汇编端口，内核与共用保护机制不复制平台寄存器实现。

cmake_minimum_required(VERSION 3.20)

# ----------------------------------------------------------------------------
# 1. 工程入口与构建选项
# ----------------------------------------------------------------------------

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(flyos_minimal
        VERSION 1.0.0
        LANGUAGES C ASM
    )
endif()

set(FLYOS_PLATFORM "s32k34x" CACHE STRING "实际端口：s32k34x或stm32f4")
set_property(CACHE FLYOS_PLATFORM PROPERTY STRINGS s32k34x stm32f4)
option(FLYOS_FPU_ENABLE "保存浮点现场；关闭时整个消费者使用soft ABI" ON)

# ----------------------------------------------------------------------------
# 2. 平台能力与配置校验
# ----------------------------------------------------------------------------

# CPU/FPU 指令集与 MPU 槽数量一起选择，避免使用了正确架构指令却验证了错误芯片能力。
if(FLYOS_PLATFORM STREQUAL "s32k34x")
    set(FLYOS_CPU cortex-m7)
    set(FLYOS_FPU fpv5-sp-d16)
    set(FLYOS_MPU_REGIONS 16)
    set(FLYOS_PLATFORM_DEFINE FLYOS_PLATFORM_S32K34X=1)
elseif(FLYOS_PLATFORM STREQUAL "stm32f4")
    set(FLYOS_CPU cortex-m4)
    set(FLYOS_FPU fpv4-sp-d16)
    set(FLYOS_MPU_REGIONS 8)
    set(FLYOS_PLATFORM_DEFINE FLYOS_PLATFORM_STM32F4=1)
else()
    message(FATAL_ERROR "不支持的FlyOS端口：${FLYOS_PLATFORM}")
endif()

if(NOT DEFINED FLYOS_PORT_CORE_HEADER)
    message(FATAL_ERROR "请通过FLYOS_PORT_CORE_HEADER和include目录注入所选端口的CMSIS设备头")
endif()

# ----------------------------------------------------------------------------
# 3. 内核目标与源码
# ----------------------------------------------------------------------------

set(FLYOS_PORT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/port/${FLYOS_PLATFORM}")

add_library(flyos_kernel STATIC
    kernel/flyos.c
    port/flyos_port.c
    "${FLYOS_PORT_DIR}/flyos_port.c"
    "${FLYOS_PORT_DIR}/flyos_port.S"
)

target_compile_features(flyos_kernel PUBLIC c_std_11)

# ----------------------------------------------------------------------------
# 4. 头文件与编译宏
# ----------------------------------------------------------------------------

target_include_directories(flyos_kernel
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/kernel"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/port"
)

target_compile_definitions(flyos_kernel
    PUBLIC
        ${FLYOS_PLATFORM_DEFINE}
        FLYOS_FPU_ENABLE=$<BOOL:${FLYOS_FPU_ENABLE}>
)

# 设备头和区域数只供端口实现使用；公开 API 不把 CMSIS 寄存器布局暴露给消费者。
target_compile_definitions(flyos_kernel
    PRIVATE
        FLYOS_PORT_CORE_HEADER="${FLYOS_PORT_CORE_HEADER}"
        FLYOS_PORT_MPU_REGIONS=${FLYOS_MPU_REGIONS}
)

if(DEFINED FLYOS_CONFIG_HEADER)
    target_compile_definitions(flyos_kernel
        PUBLIC
            FLYOS_CONFIG_HEADER="${FLYOS_CONFIG_HEADER}"
    )
endif()

# ----------------------------------------------------------------------------
# 5. 指令集与浮点 ABI
# ----------------------------------------------------------------------------

target_compile_options(flyos_kernel
    PUBLIC
        -mcpu=${FLYOS_CPU}
        -mthumb
)

target_link_options(flyos_kernel
    PUBLIC
        -mcpu=${FLYOS_CPU}
        -mthumb
)

# ABI 约束传播到消费者和最终链接，禁止把 hard/soft 调用约定混合；现场保存方式与汇编同步选择。
if(FLYOS_FPU_ENABLE)
    target_compile_options(flyos_kernel
        PUBLIC
            -mfpu=${FLYOS_FPU}
            -mfloat-abi=hard
    )

    target_link_options(flyos_kernel
        PUBLIC
            -mfpu=${FLYOS_FPU}
            -mfloat-abi=hard
    )
else()
    target_compile_options(flyos_kernel
        PUBLIC
            -mfloat-abi=soft
    )

    target_link_options(flyos_kernel
        PUBLIC
            -mfloat-abi=soft
    )
endif()

# ----------------------------------------------------------------------------
# 6. 内核私有编译约束
# ----------------------------------------------------------------------------

# 异常验证链不使用 FP 指令；浮点状态仅由受审计的汇编搬运，避免 C 辅助函数意外触发惰性保存。
target_compile_options(flyos_kernel
    PRIVATE
        "$<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-Werror;-Wconversion;-Wshadow;-Wstrict-prototypes;-mgeneral-regs-only>"
)
