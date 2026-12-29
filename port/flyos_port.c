/**
 * @file flyos_port.c
 * @brief M4/M7 共用的保护配置、受限域生命周期及现场切换编排。
 */
#include "flyos_port.h"
#include <assert.h>
#include <string.h>

#ifdef FLYOS_PORT_CORE_HEADER
#include FLYOS_PORT_CORE_HEADER
#else
#error "Define FLYOS_PORT_CORE_HEADER as an injected CMSIS device header"
#endif

/* ================================================================================= */
/* 设备能力与编译期校验 */
/* ================================================================================= */

#if __NVIC_PRIO_BITS != FLYOS_PORT_NVIC_PRIORITY_BITS
#error "NVIC priority width does not match the device"
#endif

#if FLYOS_FPU_ENABLE && (!defined(__FPU_PRESENT) || __FPU_PRESENT != 1)
#error "FLYOS_FPU_ENABLE requires an FPU-capable device"
#endif

#if !defined(__MPU_PRESENT) || __MPU_PRESENT != 1
#error "These S32K34x/STM32F4 ports require a CMSIS MPU-capable device"
#endif

static_assert(FLYOS_FRAME_MAX_BYTES >= FLYOS_FRAME_SOFTWARE_BYTES + FLYOS_FRAME_FP_SOFTWARE_BYTES +
                                           FLYOS_FRAME_EXTENDED_BYTES + sizeof(uint32_t),
              "Preserve complete worst FP frame");
static_assert(FLYOS_MAX_DOMAIN_REGIONS < FLYOS_PORT_MPU_REGIONS, "Reserve a separate MPU slot for the stack guard");

/* 监督目标从汇编直接进入板级故障出口，通用端口与主机替身在 C 中调用回调。 */
#if !FLYOS_SAFETY_ENABLE || defined(FLYOS_MONITOR_HOST)
#define PORT_FAULT_CALLBACK
#endif

/* --------------------------------------------------------------------------------- */
/* 异常编号与优先级 */
/* --------------------------------------------------------------------------------- */

/* IPSR 的异常号以向量表为基准，CMSIS 的 IRQn 以第一个外部中断为基准。 */
#define FLYOS_FIRST_EXTERNAL_EXCEPTION 16
#define FLYOS_PENDSV_EXCEPTION         ((uint32_t)(FLYOS_FIRST_EXTERNAL_EXCEPTION + PendSV_IRQn))
#define FLYOS_SYSTICK_EXCEPTION        ((uint32_t)(FLYOS_FIRST_EXTERNAL_EXCEPTION + SysTick_IRQn))

#define FLYOS_KERNEL_PRIORITY          ((1U << FLYOS_PORT_NVIC_PRIORITY_BITS) - 1U)
#define FLYOS_PRIORITY_SHIFT           (8U - FLYOS_PORT_NVIC_PRIORITY_BITS)
#define FLYOS_FPU_CPACR_MASK           UINT32_C(0x00F00000)

/* SysTick 仅在从 1 递减到 0 时请求异常，重载值至少为 1。 */
#define FLYOS_SYSTICK_MIN_CYCLES      2U

/* BASEPRI 只有低 8 位，保留一个不可能的返回值标记硬件已提供的互斥。 */
#define TICK_PRIORITY_LOCK UINT32_MAX

/* --------------------------------------------------------------------------------- */
/* 异常帧与寄存器偏移 */
/* --------------------------------------------------------------------------------- */

#define FLYOS_EXC_RETURN_PSP          UINT32_C(0xFFFFFFFD)
#define FLYOS_EXC_RETURN_MSP          UINT32_C(0xFFFFFFF9)
#define FLYOS_EXC_RETURN_BASIC        UINT32_C(0x10)
#define FLYOS_EXC_RETURN_STACK_PSP    UINT32_C(0x04)
#define FLYOS_XPSR_EXCEPTION_MASK     UINT32_C(0x1FF)
#define FLYOS_XPSR_ALIGNMENT          UINT32_C(0x200)
#define FLYOS_THUMB_ADDRESS_BIT       ((uintptr_t)1U)

/* 下标以各自帧的首个 32 位字为原点。浮点扩展不改变这些寄存器的位置。 */
#define FLYOS_SW_EXC_RETURN_INDEX     8U
#define FLYOS_HW_R0_INDEX             0U
#define FLYOS_HW_LR_INDEX             5U
#define FLYOS_HW_PC_INDEX             6U
#define FLYOS_HW_XPSR_INDEX           7U

/* 受限域采用固定完整现场，避免首次进入或恢复时继承可信浮点寄存器。 */
#if FLYOS_FPU_ENABLE
#define FLYOS_DOMAIN_EXC_RETURN     (FLYOS_EXC_RETURN_PSP & ~FLYOS_EXC_RETURN_BASIC)
#define FLYOS_DOMAIN_SOFTWARE_BYTES (FLYOS_FRAME_SOFTWARE_BYTES + FLYOS_FRAME_FP_SOFTWARE_BYTES)
#define FLYOS_DOMAIN_HARDWARE_BYTES FLYOS_FRAME_EXTENDED_BYTES
#else
#define FLYOS_DOMAIN_EXC_RETURN     FLYOS_EXC_RETURN_PSP
#define FLYOS_DOMAIN_SOFTWARE_BYTES FLYOS_FRAME_SOFTWARE_BYTES
#define FLYOS_DOMAIN_HARDWARE_BYTES FLYOS_FRAME_BASIC_BYTES
#endif

#if FLYOS_FIXED_FP_FRAME
#define FLYOS_INITIAL_SOFTWARE_BYTES FLYOS_DOMAIN_SOFTWARE_BYTES
#define FLYOS_INITIAL_FRAME_WORDS    ((FLYOS_DOMAIN_SOFTWARE_BYTES + FLYOS_DOMAIN_HARDWARE_BYTES) / sizeof(uint32_t))
#define FLYOS_INITIAL_RETURN         FLYOS_DOMAIN_EXC_RETURN
#else
#define FLYOS_INITIAL_SOFTWARE_BYTES FLYOS_FRAME_SOFTWARE_BYTES
#define FLYOS_INITIAL_FRAME_WORDS    ((FLYOS_FRAME_SOFTWARE_BYTES + FLYOS_FRAME_BASIC_BYTES) / sizeof(uint32_t))
#define FLYOS_INITIAL_RETURN         FLYOS_EXC_RETURN_PSP
#endif

/* --------------------------------------------------------------------------------- */
/* MPU 槽位与访问属性 */
/* --------------------------------------------------------------------------------- */

/* Cortex-M MPU 的区域尺寸与寄存器字段。 */
#define FLYOS_MPU_MIN_BYTES           32U
#define FLYOS_MPU_SUBREGION_MIN_BYTES 256U
#define FLYOS_MPU_SUBREGIONS          8U
#define FLYOS_MPU_DREGION_SHIFT       8U
#define FLYOS_MPU_DREGION_MASK        UINT32_C(0xFF)
#define FLYOS_MPU_SRD_SHIFT           8U
#define FLYOS_MPU_RBAR_ADDRESS_MASK   UINT32_C(0xFFFFFFE0)

/* MPU 控制位与区域访问属性。 */
#define FLYOS_MPU_ENABLE              UINT32_C(1)
#define FLYOS_MPU_PRIVDEFENA          UINT32_C(4)
#define FLYOS_MPU_XN                  UINT32_C(0x10000000)
#define FLYOS_MPU_NORMAL_SHAREABLE    UINT32_C(0x000C0000)
#define FLYOS_MPU_AP_RW               UINT32_C(0x03000000)
#define FLYOS_MPU_AP_RO               UINT32_C(0x06000000)

/* 外设地址空间的起点。 */
#define FLYOS_DEVICE_START            UINT32_C(0x40000000)

/* GCC 按此常量展开回读循环，域窗口和栈保护各占一槽。 */
enum {
    SINGLE_WINDOW_STATIC_SLOTS = FLYOS_PORT_MPU_REGIONS - 2U /* 单窗口构型需要回读的静态槽数。 */
};

/* --------------------------------------------------------------------------------- */
/* SVC 指令与分派动作 */
/* --------------------------------------------------------------------------------- */

/* 固定调用点的 Thumb SVC 指令，低八位为服务号。 */
#define FLYOS_SVC_START               UINT16_C(0xDFFF)
#define FLYOS_SVC_ENTER               UINT16_C(0xDFFE)
#define FLYOS_SVC_RETURN              UINT16_C(0xDFFD)

/* SVC 分派结果由汇编入口用于选择父帧或域帧。 */
#define FLYOS_ACTION_START            0U
#define FLYOS_ACTION_ENTER            1U
#define FLYOS_ACTION_RETURN           2U

/* ================================================================================= */
/* 受限域与内存保护类型 */
/* ================================================================================= */

/* MPU 区域快照。 */
typedef struct {
    uint32_t base;       /* 去掉 RBAR 选择位的区域基址。 */
    uint32_t attributes; /* 完整 RASR 属性，0 表示禁用。 */
} flyos_mpu_region_t;

/* 端口阶段决定可恢复的现场。监督槽另行记录是否允许丢弃，不能据此跳过父帧检查。 */
typedef enum {
    DOMAIN_IDLE,     /* 已绑定，等待所属任务发起调用。 */
    DOMAIN_PREPARED, /* 已接纳绝对截止，等待固定 ENTER SVC。 */
    DOMAIN_ACTIVE,   /* 已保存父帧，域帧可运行或被抢占。 */
    DOMAIN_RETURNING /* 已选择可信父帧，绝对截止持续到父线程完成收尾。 */
} domain_phase_t;

/* 每个父任务最多持有一个域。保存父栈和域栈时分别使用 parent_sp 与 saved_sp。 */
struct flyos_domain {
    flyos_task_t  *owner; /* 来自当前可信任务，禁止从域描述或 SVC 参数取值。 */
    domain_phase_t phase; /* 决定当前可保存和恢复的栈。 */

    uintptr_t stack_begin; /* 独立域可用栈左边界。 */
    uintptr_t stack_end;   /* 域可用栈开终点。 */
    uintptr_t guard_base;  /* 紧贴域栈之前的保护区。 */
    size_t    guard_size;  /* 保护区精确字节数。 */

    uintptr_t           saved_sp;       /* 已保存的域栈指针，与父栈指针分离。 */
    uintptr_t           parent_sp;      /* ENTER 保存的可信父现场。 */
    uint64_t            deadline_us;    /* 接纳时一次写入，不续期。 */
    flyos_domain_proc_t selected_entry; /* 从冻结表选出的入口。 */

    flyos_domain_entry_t entries[FLYOS_MAX_DOMAIN_ENTRIES]; /* 冻结入口表。 */
    size_t               entry_count;                       /* 固定容量内有效条目数。 */

    flyos_mpu_region_t regions[FLYOS_MAX_DOMAIN_REGIONS];    /* 冻结的 RBAR 和 RASR，空槽为零。 */
    uintptr_t          region_end[FLYOS_MAX_DOMAIN_REGIONS]; /* 创建时校验域间重叠的开终点。 */
    size_t             region_count;                         /* 不超过项目运行槽预算。 */
#if FLYOS_SAFETY_ENABLE
    bool isolated;    /* 本次调用允许隔离后丢弃。 */
    bool quarantined; /* 超时后封锁该域直至复位。 */
#endif
};

/* 初始化时复制范围表，启动时封存静态 MPU 槽。运行期只更新域绑定和动态映射。 */
typedef struct {
    flyos_protection_config_t layout;                              /* 指针重定向到本结构内冻结数组。 */
    flyos_memory_range_t      executable[FLYOS_MAX_MEMORY_RANGES]; /* 可信代码范围。 */
    flyos_memory_range_t      allowed[FLYOS_MAX_MEMORY_RANGES];    /* 可映射集合。 */
    flyos_memory_range_t      forbidden[FLYOS_MAX_MEMORY_RANGES];  /* 禁止集合。 */
#ifdef PORT_FAULT_CALLBACK
    flyos_fault_t fault; /* 项目故障策略。 */
#endif

    flyos_mpu_region_t baseline[FLYOS_PORT_MPU_REGIONS]; /* 按硬件槽号递增封存静态底图。 */
    uint8_t            slots[FLYOS_PORT_MPU_REGIONS];    /* 每项快照对应的静态槽号。 */
    uint32_t           baseline_control;                 /* 启动时的 MPU 启用策略。 */

    size_t domain_count; /* 已绑定永久身份数量。 */
    bool   enabled;      /* 初始化时选定的保护模式。 */
    bool   sealed;       /* 启动成功后冻结底图。 */
} protection_state_t;

/* ================================================================================= */
/* 端口状态 */
/* ================================================================================= */

/* BASEPRI 临界区允许嵌套，START SVC 仅允许成功进入一次。 */
static FLYOS_PRIVILEGED_DATA uint32_t critical_nesting;
static FLYOS_PRIVILEGED_DATA bool     first_svc_done;

/* 域按绑定顺序分配，只有前 domain_count 项可供查找。 */
static FLYOS_PRIVILEGED_DATA protection_state_t protection;
static FLYOS_PRIVILEGED_DATA flyos_domain_t     domain_pool[FLYOS_MAX_DOMAINS];

/* ================================================================================= */
/* 内存与异常帧校验 */
/* ================================================================================= */

/**
 * @brief 逐字节复制，避免外部库引入 FP 指令。
 *
 * @param[out] destination 至少 bytes 字节的可写目标。
 * @param[in] source 至少 bytes 字节的稳定源，与目标不重叠。
 * @param[in] bytes 已校验的复制字节数。
 */
static void integer_copy(void *destination, const void *source, size_t bytes)
{
    uint8_t volatile       *out = destination;
    const uint8_t volatile *in  = source;
    for (size_t index = 0U; index < bytes; index++) {
        out[index] = in[index];
    }
}

/**
 * @brief 逐字节清零，避免外部库引入 FP 指令。
 *
 * @param[out] destination 已校验且容量足够的可写目标。
 * @param[in] bytes 清零字节数。
 */
static void integer_clear(void *destination, size_t bytes)
{
    uint8_t volatile *out = destination;
    for (size_t index = 0U; index < bytes; index++) {
        out[index] = 0U;
    }
}

/* --------------------------------------------------------------------------------- */
/* 异常帧边界 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 验证异常返回编码和帧长，再读取 xPSR 确认线程状态与对齐补字。
 *
 * @param[in] sp 已核对栈下界的硬件帧起点。
 * @param[in] exc_return 硬件提供的异常返回编码。
 * @param[in] available 从 sp 到可用栈上界的字节数。
 * @param[in] psp 为 true 时要求使用 PSP，否则要求使用 MSP。
 * @return 返回模式匹配且完整帧可读时返回 true，否则返回 false。
 */
static inline bool frame_hardware_valid(uintptr_t sp, uint32_t exc_return, size_t available, bool psp)
{
    uint32_t basic_return = psp ? FLYOS_EXC_RETURN_PSP : FLYOS_EXC_RETURN_MSP;
    size_t   bytes        = FLYOS_FRAME_BASIC_BYTES;
    if (exc_return != basic_return) {
#if FLYOS_FPU_ENABLE
        if (exc_return != (basic_return & ~FLYOS_EXC_RETURN_BASIC)) {
            return false;
        }
        bytes = FLYOS_FRAME_EXTENDED_BYTES;
#else
        return false;
#endif
    }
    if ((sp & (FLYOS_STACK_ALIGNMENT - 1U)) != 0U || available < bytes) {
        return false;
    }
    uint32_t xpsr = ((const uint32_t *)sp)[FLYOS_HW_XPSR_INDEX];
    if ((xpsr & (FLYOS_FRAME_XPSR_THUMB | FLYOS_XPSR_EXCEPTION_MASK)) != FLYOS_FRAME_XPSR_THUMB) {
        return false;
    }
    return (xpsr & FLYOS_XPSR_ALIGNMENT) == 0U || available >= bytes + sizeof(uint32_t);
}

/**
 * @brief 校验整数和 FP 软件现场的保存空间。
 *
 * @param[in] sp 硬件帧起点。
 * @param[in] exc_return PSP 线程返回编码。
 * @param[in] begin 栈左边界。
 * @param[in] end 栈右边界。
 * @return true 为硬件帧及下方软件保存空间均有效。
 */
static bool frame_save_valid(uintptr_t sp, uint32_t exc_return, uintptr_t begin, uintptr_t end)
{
#if FLYOS_FIXED_FP_FRAME
    if (exc_return != FLYOS_INITIAL_RETURN) {
        return false;
    }
#endif
    if (sp < begin || sp > end) {
        return false;
    }
    if (!frame_hardware_valid(sp, exc_return, end - sp, true)) {
        return false;
    }
    size_t bytes = FLYOS_FRAME_SOFTWARE_BYTES;
    if ((exc_return & FLYOS_EXC_RETURN_BASIC) == 0U) {
        bytes += FLYOS_FRAME_FP_SOFTWARE_BYTES;
    }
    return sp - begin >= bytes;
}

/**
 * @brief 先验证软件帧范围，再读取返回编码及硬件帧。
 *
 * @param[in] sp 已保存的软件帧起点。
 * @param[in] begin 栈左边界。
 * @param[in] end 栈右边界。
 * @return true 为完整保存帧可按端口格式恢复。
 * @note 软件帧允许 4 字节对齐，硬件帧须满足 8 字节对齐。
 */
static inline bool frame_saved_valid(uintptr_t sp, uintptr_t begin, uintptr_t end)
{
#if FLYOS_FIXED_FP_FRAME
    /* 先核对固定长度，避免读取未验证的返回编码。 */
    if (sp < begin || sp > end) {
        return false;
    }
    if (end - sp < FLYOS_INITIAL_FRAME_WORDS * sizeof(uint32_t) ||
        (sp & (FLYOS_STACK_ALIGNMENT - 1U)) != sizeof(uint32_t)) {
        return false;
    }
    if (((const uint32_t *)sp)[FLYOS_SW_EXC_RETURN_INDEX] != FLYOS_INITIAL_RETURN) {
        return false;
    }
    return frame_hardware_valid(sp + FLYOS_INITIAL_SOFTWARE_BYTES, FLYOS_INITIAL_RETURN,
                                end - sp - FLYOS_INITIAL_SOFTWARE_BYTES, true);
#else
    if (sp % sizeof(uint32_t) != 0U || sp < begin) {
        return false;
    }
    if (sp > end || end - sp < FLYOS_FRAME_SOFTWARE_BYTES) {
        return false;
    }
    /* 先保证整数软件帧可读，再信任其中的返回编码来决定是否还需验证高 FP 保存区。 */
    uint32_t exc_return = ((const uint32_t *)sp)[FLYOS_SW_EXC_RETURN_INDEX];
    size_t   bytes      = FLYOS_FRAME_SOFTWARE_BYTES;
    if ((exc_return & FLYOS_EXC_RETURN_BASIC) == 0U) {
        bytes += FLYOS_FRAME_FP_SOFTWARE_BYTES;
        if (end - sp < bytes) {
            return false;
        }
    }
    return frame_hardware_valid(sp + bytes, exc_return, end - sp - bytes, true);
#endif
}

/* --------------------------------------------------------------------------------- */
/* 存储范围 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 比较两个半开范围是否相交。
 *
 * @param[in] first 第一个合法半开区间起点。
 * @param[in] last 第一个合法半开区间终点。
 * @param[in] begin 第二个合法半开区间起点。
 * @param[in] end 第二个合法半开区间终点。
 * @return true 为相交，端点相邻不算重叠。
 */
static bool ranges_overlap(uintptr_t first, uintptr_t last, uintptr_t begin, uintptr_t end)
{
    return first < end && begin < last;
}

/**
 * @brief 检查候选是否由单个授权范围完整覆盖。
 *
 * @param[in] ranges 稳定范围表，count 为 0 时允许为空。
 * @param[in] count 表内有效条目数。
 * @param[in] begin 候选半开区间起点。
 * @param[in] end 候选半开区间终点。
 * @return true 为单个表项完整包含候选范围，空或反向范围返回 false。
 */
static bool range_in(const flyos_memory_range_t *ranges, size_t count, uintptr_t begin, uintptr_t end)
{
    if (begin >= end) {
        return false;
    }
    for (size_t index = 0U; index < count; index++) {
        if (begin >= ranges[index].begin && end <= ranges[index].end) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 检查候选栈或域窗口能否与内核存储分离。
 *
 * @param[in] begin 候选范围的首地址。
 * @param[in] end 已确认无回绕的结束地址，不含该字节。
 * @return 与任务、端口状态或受保护的 MSP 栈相交时返回 true，否则返回 false。
 */
static bool overlaps_kernel_storage(uintptr_t begin, uintptr_t end)
{
    if (flyos_task_storage_overlaps(begin, end)) {
        return true;
    }
    if (ranges_overlap(begin, end, (uintptr_t)&protection, (uintptr_t)(&protection + 1)) ||
        ranges_overlap(begin, end, (uintptr_t)domain_pool, (uintptr_t)(domain_pool + FLYOS_MAX_DOMAINS))) {
        return true;
    }
    if (ranges_overlap(begin, end, (uintptr_t)&first_svc_done, (uintptr_t)(&first_svc_done + 1)) ||
        ranges_overlap(begin, end, (uintptr_t)&critical_nesting, (uintptr_t)(&critical_nesting + 1))) {
        return true;
    }
    const flyos_memory_range_t *msp = &protection.layout.msp_stack;
    return protection.enabled && ranges_overlap(begin, end, msp->begin, msp->end);
}

/**
 * @brief 检查候选是否触及项目禁区或可信存储。
 *
 * @param[in] begin 已确认无回绕的候选起点。
 * @param[in] end 候选半开终点。
 * @return true 为与任一禁止范围相交。
 */
static bool range_forbidden(uintptr_t begin, uintptr_t end)
{
    for (size_t index = 0U; index < protection.layout.forbidden_count; index++) {
        if (ranges_overlap(begin, end, protection.forbidden[index].begin, protection.forbidden[index].end)) {
            return true;
        }
    }
    return overlaps_kernel_storage(begin, end);
}

/**
 * @brief 检查范围表容量与各项边界。
 *
 * @param[in] ranges 调用期间稳定的非空范围表。
 * @param[in] count 条目数，必须在公开容量内。
 * @return true 为条目数合法且每项 begin < end。
 */
static bool range_table_valid(const flyos_memory_range_t *ranges, size_t count)
{
    if (ranges == NULL || count == 0U) {
        return false;
    }
    if (count > FLYOS_MAX_MEMORY_RANGES) {
        return false;
    }
    for (size_t index = 0U; index < count; index++) {
        if (ranges[index].begin >= ranges[index].end) {
            return false;
        }
    }
    return true;
}

/* ================================================================================= */
/* MPU 槽位管理 */
/* ================================================================================= */

/**
 * @brief 检查 MPU 区域大小、对齐与地址范围。
 *
 * @param[in] base MPU 候选基址。
 * @param[in] bytes MPU 候选字节数。
 * @return true 为大小、对齐及地址范围可编码。
 */
static bool mpu_geometry_valid(uintptr_t base, size_t bytes)
{
    if (bytes < FLYOS_MPU_MIN_BYTES || (bytes & (bytes - 1U)) != 0U) {
        return false;
    }
    if (bytes > UINT32_MAX || base > UINT32_MAX) {
        return false;
    }
    return (base & (bytes - 1U)) == 0U && bytes <= UINTPTR_MAX - base;
}

/**
 * @brief 选择槽并读取基址和属性。
 *
 * @param[in] index 合法槽号，调用者已串行化 MPU 访问。
 * @return 该槽的基址和属性，RNR 保持所选槽号。
 */
static flyos_mpu_region_t mpu_region_read(uint32_t index)
{
    MPU->RNR = index;
    flyos_mpu_region_t region;
    region.base       = MPU->RBAR & FLYOS_MPU_RBAR_ADDRESS_MASK;
    region.attributes = MPU->RASR;
    return region;
}

/**
 * @brief 先禁用槽，再更新基址和属性。
 *
 * @param[in] index 端口独占且合法的运行槽号。
 * @param[in] region 经保护端口校验的完整槽内容。
 * @note 调用者负责 PRIMASK 窗口及屏障，不关闭整套 MPU。
 */
static void mpu_region_write(uint32_t index, flyos_mpu_region_t region)
{
    MPU->RNR  = index;
    MPU->RASR = 0U;
    MPU->RBAR = region.base;
    MPU->RASR = region.attributes;
}

/**
 * @brief 判断槽是否由运行窗口或 guard 独占。
 *
 * @param[in] index 正在核对的硬件槽号。
 * @return 域窗口或栈保护区返回 true，静态底图槽返回 false。
 */
static bool mpu_runtime_slot(uint32_t index)
{
    uint32_t first = protection.layout.domain_region_first;
    if (index == protection.layout.stack_guard_region) {
        return true;
    }
    return index >= first && index - first < protection.layout.domain_region_count;
}

/**
 * @brief 按封存顺序回读静态槽。RBAR 只比较地址位，RASR 逐位核对。
 *
 * @param[in] count 扣除域窗口和栈保护后的静态槽数。
 * @return 全部槽与启动快照一致时返回 true，任一差异返回 false。
 */
static inline bool mpu_static_matches(uint32_t count)
{
    uint32_t base_diff = 0U;
    uint32_t attr_diff = 0U;
#pragma GCC unroll SINGLE_WINDOW_STATIC_SLOTS
    for (uint32_t i = 0U; i < count; ++i) {
#ifdef FLYOS_MPU_DOMAIN_SLOT
        /* 末槽为栈保护，遍历中只需跳过固定域槽。 */
        MPU->RNR = i + (i >= FLYOS_MPU_DOMAIN_SLOT);
#else
        MPU->RNR = protection.slots[i];
#endif
        base_diff |= MPU->RBAR ^ protection.baseline[i].base;
        attr_diff |= MPU->RASR ^ protection.baseline[i].attributes;
    }
    return ((base_diff & FLYOS_MPU_RBAR_ADDRESS_MASK) | attr_diff) == 0U;
}

/**
 * @brief 读取独立于 RNR 的 TYPE 寄存器，允许在屏蔽中断前检查容量。
 *
 * @return 硬件区域数与启动配置一致时返回 true，否则返回 false。
 */
static inline bool mpu_capacity_valid(void)
{
    uint32_t regions = (MPU->TYPE >> FLYOS_MPU_DREGION_SHIFT) & FLYOS_MPU_DREGION_MASK;
    return regions == protection.layout.expected_regions;
}

/**
 * @brief 保存静态映射，遍历结束后恢复原来的 RNR。
 *
 * @return MPU 已启用、特权背景区已关闭且动态槽空闲时封存成功，否则返回 false。
 */
static bool mpu_seal_baseline(void)
{
    uint32_t control = MPU->CTRL;
    if ((control & (FLYOS_MPU_ENABLE | FLYOS_MPU_PRIVDEFENA)) != FLYOS_MPU_ENABLE ||
        !mpu_capacity_valid()) {
        return false;
    }

    /* 封存所有静态槽。即使发现运行槽未关闭，也必须恢复原 RNR。 */
    uint32_t original = MPU->RNR;
    uint32_t count    = 0U;
    bool     valid    = true;
    for (uint32_t index = 0U; index < FLYOS_PORT_MPU_REGIONS; ++index) {
        flyos_mpu_region_t region = mpu_region_read(index);
        if (mpu_runtime_slot(index)) {
            if ((region.attributes & FLYOS_MPU_ENABLE) != 0U) {
                valid = false;
            }
            continue;
        }
        protection.slots[count]    = (uint8_t)index;
        protection.baseline[count] = region;
        ++count;
    }
    MPU->RNR = original;
    if (valid) {
        protection.baseline_control = control;
        protection.sealed           = true;
    }
    return valid;
}

/**
 * @brief 把合法区域大小编码到 RASR.SIZE。
 *
 * @param[in] bytes 已经确认至少 32 字节的 2 次幂大小。
 * @return RASR.SIZE 字段编码。
 */
static uint32_t mpu_size_bits(size_t bytes)
{
    /* 合法大小只有一个置位，尾零数就是以 2 为底的指数。 */
    uint32_t exponent = (uint32_t)__builtin_ctz((uint32_t)bytes);
    return (exponent - 1U) << 1U;
}

/**
 * @brief 安装域窗口与栈保护区，保持 MPU 启用。
 *
 * @param[in] domain 冻结域，NULL 表示恢复父任务并禁用域窗口。
 * @param[in] parent 可信父任务上下文，提供父栈保护区。
 * @note 清除未使用的域槽，最高槽安装不可访问的保护区，出口恢复原 PRIMASK。
 */
static void mpu_select(const flyos_domain_t *domain, const flyos_context_t *parent)
{
    if (!protection.enabled) {
        return;
    }
    uintptr_t guard_base = domain != NULL ? domain->guard_base : parent->guard_base;
    size_t    guard_size = domain != NULL ? domain->guard_size : parent->guard_size;
    if (!mpu_geometry_valid(guard_base, guard_size)) {
        flyos_port_protection_fault(FLYOS_FAULT_MPU);
    }
    flyos_mpu_region_t guard = {
        .base       = (uint32_t)guard_base,
        .attributes = FLYOS_MPU_ENABLE | FLYOS_MPU_XN | mpu_size_bits(guard_size),
    };

    /* 可信布局在启动时冻结。先检查容量和窗口边界，缩短全局中断屏蔽时间。 */
    uint32_t domain_slots = protection.layout.domain_region_count;
#ifdef FLYOS_MPU_DOMAIN_SLOT
    bool layout_valid = domain_slots == 1U && protection.layout.domain_region_first == FLYOS_MPU_DOMAIN_SLOT;
#else
    bool layout_valid = domain_slots != 0U && domain_slots <= FLYOS_MAX_DOMAIN_REGIONS;
#endif
    bool layout_ready = layout_valid && protection.sealed;
    if (!layout_ready || !mpu_capacity_valid()) {
        flyos_port_protection_fault(FLYOS_FAULT_MPU);
    }

    /* 保护 CTRL 回读以及所有依赖 RNR 的槽访问，末槽由栈保护独占。 */
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    uint32_t control       = MPU->CTRL;
    bool     control_valid = control == protection.baseline_control &&
                             (control & (FLYOS_MPU_ENABLE | FLYOS_MPU_PRIVDEFENA)) == FLYOS_MPU_ENABLE;
    if (!control_valid || !mpu_static_matches(FLYOS_PORT_MPU_REGIONS - 1U - domain_slots)) {
        flyos_port_protection_fault(FLYOS_FAULT_MPU);
    }
    __DSB();
    const flyos_mpu_region_t disabled = { 0 };
#ifdef FLYOS_MPU_DOMAIN_SLOT
    mpu_region_write(FLYOS_MPU_DOMAIN_SLOT, domain != NULL ? domain->regions[0] : disabled);
#else
    for (uint32_t index = 0U; index < domain_slots; ++index) {
        flyos_mpu_region_t mapping = domain != NULL ? domain->regions[index] : disabled;
        mpu_region_write(protection.layout.domain_region_first + index, mapping);
    }
#endif
    mpu_region_write(FLYOS_PORT_MPU_REGIONS - 1U, guard);
    __DSB();
    __ISB();
    __set_PRIMASK(primask);
}

/* ================================================================================= */
/* Cortex-M 调用现场与临界区 */
/* ================================================================================= */

/**
 * @brief 按已读取的异常号核对 ISR 身份、分组及调用阈值。
 *
 * @param[in] exception IPSR 中的异常号。
 * @return true 为允许调用内核的异常。
 */
static inline bool exception_allowed(uint32_t exception)
{
    bool scheduler_irq = exception == FLYOS_PENDSV_EXCEPTION || exception == FLYOS_SYSTICK_EXCEPTION;
    if (exception < FLYOS_FIRST_EXTERNAL_EXCEPTION && !scheduler_irq) {
        return false;
    }
    uint32_t grouping = NVIC_GetPriorityGrouping();
    if (grouping != FLYOS_PORT_PRIORITY_GROUPING) {
        return false;
    }
    const uint32_t threshold = FLYOS_MAX_SYSCALL_PRIORITY >> FLYOS_PRIORITY_SHIFT;
    if (exception == FLYOS_SYSTICK_EXCEPTION) {
        return NVIC_GetPriority(SysTick_IRQn) >= threshold;
    }
    IRQn_Type irq = (IRQn_Type)((int32_t)exception - FLYOS_FIRST_EXTERNAL_EXCEPTION);
    return NVIC_GetPriority(irq) >= threshold;
}

/**
 * @brief 仅在线程模式读取特权位，异常模式按同一次 IPSR 采样检查优先级。
 *
 * @return true 为允许进入临界区或请求切换的调用现场。
 */
static inline bool caller_allowed(void)
{
    uint32_t exception = __get_IPSR();
    if (exception == 0U) {
        return (__get_CONTROL() & FLYOS_CONTROL_NPRIV) == 0U;
    }
    return exception_allowed(exception);
}

/**
 * @brief 在全局中断屏蔽期间收紧 BASEPRI 并登记一层临界区。
 *
 * @return 进入前的 BASEPRI。嵌套计数溢出时触发上下文故障。
 */
static inline uint32_t enter_critical(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    uint32_t original = __get_BASEPRI();
    __set_BASEPRI_MAX(FLYOS_MAX_SYSCALL_PRIORITY);
    __DSB();
    __ISB();
    if (critical_nesting == UINT32_MAX) {
        flyos_port_context_fault();
    }
    critical_nesting++;
    __set_PRIMASK(primask);
    return original;
}

/* ================================================================================= */
/* 受限域绑定与窗口校验 */
/* ================================================================================= */

/**
 * @brief 按 owner 身份查找已绑定域。
 *
 * @param[in] owner 只用于身份比较的任务句柄。
 * @return 匹配的域，未绑定时为 NULL。
 * @note 调用者须串行化域绑定和状态访问。
 */
static flyos_domain_t *domain_for_owner(const flyos_task_t *owner)
{
    for (size_t index = 0U; index < protection.domain_count; index++) {
        if (domain_pool[index].owner == owner) {
            return &domain_pool[index];
        }
    }
    return NULL;
}

/**
 * @brief 检查域窗口的几何、权限与访问范围。
 *
 * @param[in] region 尚未发布的单个域窗口描述。
 * @return true 为几何、权限及全部启用子区均合法。
 * @note 与已绑定域按完整区域比较，包括其关闭子区。
 */
static bool domain_region_valid(const flyos_region_config_t *region)
{
    if (!mpu_geometry_valid(region->base, region->size)) {
        return false;
    }
    if (region->access != FLYOS_REGION_READ_ONLY && region->access != FLYOS_REGION_READ_WRITE) {
        return false;
    }
    if (region->execute && region->access != FLYOS_REGION_READ_ONLY) {
        return false;
    }
    if (region->size < FLYOS_MPU_SUBREGION_MIN_BYTES && region->subregion_disable != 0U) {
        return false;
    }
    if (region->subregion_disable == UINT8_MAX || region->base >= FLYOS_DEVICE_START) {
        return false;
    }
    if (region->size > FLYOS_DEVICE_START - region->base) {
        return false;
    }
    /* 小于 256 字节没有子区，更大区域按八等份只核对实际启用块，不因向外取整扩大授权。 */
    size_t chunks      = region->size >= FLYOS_MPU_SUBREGION_MIN_BYTES ? FLYOS_MPU_SUBREGIONS : 1U;
    size_t chunk_bytes = region->size / chunks;
    for (size_t index = 0U; index < chunks; index++) {
        if ((region->subregion_disable & (1U << index)) != 0U) {
            continue;
        }
        uintptr_t begin = region->base + index * chunk_bytes;
        uintptr_t end   = begin + chunk_bytes;
        if (!range_in(protection.allowed, protection.layout.allowed_count, begin, end) ||
            range_forbidden(begin, end)) {
            return false;
        }
        if (region->execute &&
            !range_in(protection.executable, protection.layout.executable_count, begin, end)) {
            return false;
        }
        for (size_t other = 0U; other < protection.domain_count; other++) {
            const flyos_domain_t *domain = &domain_pool[other];
            if (ranges_overlap(begin, end, domain->guard_base, domain->stack_end)) {
                return false;
            }
            for (size_t slot = 0U; slot < domain->region_count; slot++) {
                if (ranges_overlap(begin, end, domain->regions[slot].base, domain->region_end[slot])) {
                    return false;
                }
            }
        }
    }
    return true;
}

/**
 * @brief 检查域栈是否由完整 RW/XN 窗口覆盖。
 *
 * @param[in] region 已经通过单窗口检查的冻结候选。
 * @param[in] begin 域栈起点。
 * @param[in] end 域栈半开终点。
 * @return true 为单个 RW/XN 窗口完整覆盖栈且无关闭子区。
 */
static bool region_covers_stack(const flyos_region_config_t *region, uintptr_t begin, uintptr_t end)
{
    if (region->access != FLYOS_REGION_READ_WRITE || region->execute) {
        return false;
    }
    if (begin < region->base || end > region->base + region->size) {
        return false;
    }
    if (region->size >= FLYOS_MPU_SUBREGION_MIN_BYTES) {
        size_t chunk = region->size / FLYOS_MPU_SUBREGIONS;
        for (size_t index = 0U; index < FLYOS_MPU_SUBREGIONS; index++) {
            uintptr_t low = region->base + index * chunk;
            if ((region->subregion_disable & (1U << index)) != 0U &&
                ranges_overlap(begin, end, low, low + chunk)) {
                return false;
            }
        }
    }
    return true;
}

/**
 * @brief 校验入口的 Thumb 标记、首个半字范围以及入口编号唯一性。
 *
 * @param[in] config 已核对入口表地址与长度的绑定配置，调用期间保持不变。
 * @return 所有入口均可用时返回 true，否则返回 false。此处不读取入口指令。
 */
static bool domain_entries_valid(const flyos_domain_config_t *config)
{
    for (size_t index = 0U; index < config->entry_count; index++) {
        uintptr_t entry   = (uintptr_t)config->entries[index].proc;
        uintptr_t address = entry & ~FLYOS_THUMB_ADDRESS_BIT;
        if ((entry & FLYOS_THUMB_ADDRESS_BIT) == 0U || address > UINTPTR_MAX - sizeof(uint16_t)) {
            return false;
        }
        uintptr_t end = address + sizeof(uint16_t);
        if (!range_in(protection.executable, protection.layout.executable_count, address, end)) {
            return false;
        }
        for (size_t previous = 0U; previous < index; previous++) {
            if (config->entries[previous].entry_id == config->entries[index].entry_id) {
                return false;
            }
        }
    }
    return true;
}

/**
 * @brief 检查域窗口彼此不重叠，且一个可写、不可执行的窗口覆盖完整域栈。
 *
 * @param[in] config 已检查表长度的非空域配置，调用期间借用。
 * @param[in] begin 已验证的域栈起点。
 * @param[in] end 域栈开终点，须大于起点。
 * @return 所有区域合法且覆盖域栈时返回 true，否则返回 false。
 */
static bool domain_windows_valid(const flyos_domain_config_t *config, uintptr_t begin, uintptr_t end)
{
    bool stack_mapped = false;
    for (size_t index = 0U; index < config->region_count; index++) {
        const flyos_region_config_t *region = &config->regions[index];
        if (!domain_region_valid(region)) {
            return false;
        }
        if (region_covers_stack(region, begin, end)) {
            stack_mapped = true;
        }
        for (size_t previous = 0U; previous < index; previous++) {
            const flyos_region_config_t *other = &config->regions[previous];
            if (ranges_overlap(region->base, region->base + region->size,
                               other->base, other->base + other->size)) {
                return false;
            }
        }
    }
    return stack_mapped;
}

/**
 * @brief 在临界区内校验并发布域绑定。
 *
 * @param[in] config 调用期间借用的域配置及入口、窗口表。
 * @param[out] out 非空句柄输出，只有全部检查通过后才写入。
 * @return OK 成功，INVALID 配置错误，STATE 为上下文或容量拒绝。
 */
static flyos_status_t domain_bind_locked(const flyos_domain_config_t *config, flyos_domain_t **out)
{
    if (!protection.enabled || !protection.sealed) {
        return FLYOS_STATE;
    }
    flyos_task_t *owner = flyos_context_owner();
    if (owner == NULL || domain_for_owner(owner) != NULL) {
        return FLYOS_STATE;
    }
    if (protection.domain_count >= FLYOS_MAX_DOMAINS) {
        return FLYOS_STATE;
    }
    if (config == NULL || out == NULL) {
        return FLYOS_INVALID;
    }

    if (config->entries == NULL || config->entry_count == 0U) {
        return FLYOS_INVALID;
    }
    if (config->entry_count > FLYOS_MAX_DOMAIN_ENTRIES) {
        return FLYOS_INVALID;
    }
    if (config->regions == NULL || config->region_count == 0U) {
        return FLYOS_INVALID;
    }
    if (config->region_count > protection.layout.domain_region_count) {
        return FLYOS_INVALID;
    }

    if (!flyos_port_stack_valid(config->stack_buffer, config->stack_size,
                                config->guard_buffer, config->guard_size)) {
        return FLYOS_INVALID;
    }
    uintptr_t begin = (uintptr_t)config->stack_buffer;
    uintptr_t end   = begin + config->stack_size;
    uintptr_t guard = (uintptr_t)config->guard_buffer;
    if (range_forbidden(guard, end) ||
        !range_in(protection.allowed, protection.layout.allowed_count, guard, end)) {
        return FLYOS_INVALID;
    }
    if (!domain_entries_valid(config) || !domain_windows_valid(config, begin, end)) {
        return FLYOS_INVALID;
    }

    /* 入口和映射按值保存，调用方的表只在绑定期间有效。 */
    flyos_domain_t *domain = &domain_pool[protection.domain_count];
    domain->owner          = owner;
    domain->stack_begin    = begin;
    domain->stack_end      = end;
    domain->guard_base     = guard;
    domain->guard_size     = config->guard_size;
    domain->entry_count    = config->entry_count;
    domain->region_count   = config->region_count;

    integer_copy(domain->entries, config->entries, config->entry_count * sizeof(*config->entries));
    for (size_t index = 0U; index < config->region_count; ++index) {
        const flyos_region_config_t *region = &config->regions[index];

        uint32_t access     = region->access == FLYOS_REGION_READ_WRITE ? FLYOS_MPU_AP_RW : FLYOS_MPU_AP_RO;
        uint32_t subregions = (uint32_t)region->subregion_disable << FLYOS_MPU_SRD_SHIFT;
        uint32_t execute    = region->execute ? 0U : FLYOS_MPU_XN;

        domain->region_end[index]         = region->base + region->size;
        domain->regions[index].base       = (uint32_t)region->base;
        domain->regions[index].attributes = FLYOS_MPU_ENABLE | FLYOS_MPU_NORMAL_SHAREABLE | access |
                                            mpu_size_bits(region->size) | subregions | execute;
    }

    domain->phase = DOMAIN_IDLE;
    flyos_context_current()->domain = domain;
    protection.domain_count++;
    *out = domain;
    return FLYOS_OK;
}

/* --------------------------------------------------------------------------------- */
/* 调用身份与入口解析 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 确认调用者持有空闲域。匹配静态池身份后才允许解引用句柄。
 *
 * @param[in] domain 线程传入的待核实句柄。空值、所有权错误和重复进入均触发域故障。
 */
static void domain_require_owner(const flyos_domain_t *domain)
{
    bool found = false;
    for (size_t index = 0U; index < protection.domain_count; index++) {
        if (domain == &domain_pool[index]) {
            found = true;
        }
    }
    if (!found) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }

    flyos_task_t *owner = flyos_context_owner();
    if (domain->owner != owner || domain->phase != DOMAIN_IDLE) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
}

/**
 * @brief 在已冻结的入口表中选择本次调用的函数。
 *
 * @param[in] domain 当前线程持有的非空常驻域。
 * @param[in] entry_id 绑定时登记的唯一标识。
 * @return 由域持有的非空入口指针。未登记的标识触发域故障。
 */
static flyos_domain_proc_t domain_resolve_entry(const flyos_domain_t *domain, uint32_t entry_id)
{
    flyos_domain_proc_t entry = NULL;
    for (size_t index = 0U; index < domain->entry_count; index++) {
        if (domain->entries[index].entry_id == entry_id) {
            entry = domain->entries[index].proc;
        }
    }
    if (entry == NULL) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    return entry;
}

/* --------------------------------------------------------------------------------- */
/* 调用期限与父帧恢复 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 检查域的绝对截止。
 *
 * @param[in] domain 已接纳且期限冻结的域。
 * @note 等待、执行和抢占共用同一绝对截止，不因重新调度续期。
 */
static void domain_require_deadline(const flyos_domain_t *domain)
{
    uint64_t now_us = flyos_clock_sample();
    if (now_us < domain->deadline_us) {
        return;
    }
#if FLYOS_SAFETY_ENABLE
    /* 可丢弃域由 PendSV 或父线程收尾。PREPARED 阶段尚无可信父帧。 */
    if (domain->isolated) {
        if (domain->phase == DOMAIN_ACTIVE || domain->phase == DOMAIN_RETURNING) {
            return;
        }
    }
#endif
    flyos_port_protection_fault(FLYOS_FAULT_TIMEOUT);
}

#if FLYOS_SAFETY_ENABLE
/**
 * @brief 判定可丢弃域是否需要从活动状态退出。
 *
 * @param[in] domain 已启用隔离的域。
 * @return 域处于活动状态且监督或逻辑时钟判定超时时返回 true。
 * @note 监督已报超时时跳过逻辑时钟采样，保持原故障处置顺序。
 */
static bool domain_recovery_due(const flyos_domain_t *domain)
{
    if (domain->phase != DOMAIN_ACTIVE) {
        return false;
    }
    uint32_t slot = flyos_current_user_priority();
    if (flyos_domain_deadline_expired(slot)) {
        return true;
    }
    uint64_t now_us = flyos_clock_sample();
    return now_us >= domain->deadline_us;
}
#endif

/**
 * @brief 核对域帧格式，防止继承可信浮点现场。
 *
 * @param[in] exc_return 已经通过范围检查的异常返回编码。
 */
static void domain_require_frame_format(uint32_t exc_return)
{
    if (exc_return != FLYOS_DOMAIN_EXC_RETURN) {
        flyos_port_frame_fault();
    }
}

/**
 * @brief 校验可信父帧，结束域执行并交回父线程。
 *
 * @param[in,out] domain 待退出的活动域，恢复后清除两个保存指针。
 * @param[in,out] parent 绑定该域的可信父现场。
 * @param[in] discarded 是否丢弃本次调用结果。
 * @note 正常返回和超时退出均只使用内核保存的返回地址。
 */
static void domain_restore_parent(flyos_domain_t *domain, flyos_context_t *parent, bool discarded)
{
#if FLYOS_SAFETY_ENABLE
    uintptr_t saved = domain->parent_sp;
    if (saved == 0U || saved != parent->saved_sp) {
        flyos_port_frame_fault();
    }
    if (!frame_saved_valid(saved, parent->stack_begin, parent->stack_end)) {
        flyos_port_frame_fault();
    }
    const uint32_t *frame = (const uint32_t *)saved;
    size_t          bytes = FLYOS_FRAME_SOFTWARE_BYTES;
    if ((frame[FLYOS_SW_EXC_RETURN_INDEX] & FLYOS_EXC_RETURN_BASIC) == 0U) {
        bytes += FLYOS_FRAME_FP_SOFTWARE_BYTES;
    }
    const uint32_t *hardware = (const uint32_t *)(saved + bytes);
    if (hardware[FLYOS_HW_PC_INDEX] != ((uintptr_t)flyos_port_domain_enter_resume & ~FLYOS_THUMB_ADDRESS_BIT)) {
        flyos_port_frame_fault();
    }
    domain->quarantined = discarded;
#else
    (void)discarded;
    parent->saved_sp = domain->parent_sp;
#endif
    domain->phase     = DOMAIN_RETURNING;
    domain->parent_sp = 0U;
    domain->saved_sp  = 0U;
}

/**
 * @brief 在已安装的映射中校验目标帧，并设置线程权限。
 *
 * @param[in] parent 当前可信父任务现场。
 * @param[in] active 正在恢复的活动域，为 NULL 时恢复父任务。
 * @return 校验通过的软件帧起点，供异常出口恢复寄存器。
 */
static inline uintptr_t context_restore(const flyos_context_t *parent, const flyos_domain_t *active)
{
    uintptr_t begin    = active != NULL ? active->stack_begin : parent->stack_begin;
    uintptr_t end      = active != NULL ? active->stack_end : parent->stack_end;
    uintptr_t saved_sp = active != NULL ? active->saved_sp : parent->saved_sp;
    if (!frame_saved_valid(saved_sp, begin, end)) {
        flyos_port_frame_fault();
    }
    if (active != NULL) {
        domain_require_frame_format(((const uint32_t *)saved_sp)[FLYOS_SW_EXC_RETURN_INDEX]);
    }
    /* CMSIS 的 __set_CONTROL 已包含 ISB。 */
    __set_CONTROL(active != NULL ? FLYOS_CONTROL_THREAD_MASK : FLYOS_CONTROL_SPSEL);
    return saved_sp;
}

/* --------------------------------------------------------------------------------- */
/* SVC 指令与域帧构造 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 先核对异常返回地址及指令所在半开区间，再读取 SVC 半字。
 *
 * @param[in] pc 已校验硬件帧中的续址，尚未确认来源。
 * @return 续址前的指令编码。地址无效或未经授权时进入上下文故障。
 */
static uint16_t svc_read_instruction(uintptr_t pc)
{
    if ((pc & FLYOS_THUMB_ADDRESS_BIT) != 0U || pc < sizeof(uint16_t)) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    if (protection.enabled) {
        if (!range_in(protection.executable, protection.layout.executable_count, pc - sizeof(uint16_t), pc)) {
            flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
        }
    } else if (pc != ((uintptr_t)flyos_port_start_resume & ~FLYOS_THUMB_ADDRESS_BIT)) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    return *(const uint16_t *)(pc - sizeof(uint16_t));
}

/**
 * @brief 执行冻结入口，再从固定 SVC 返回。
 *
 * @param[in] entry 由初始 r0 交付的冻结入口。
 */
static void domain_entry(flyos_domain_proc_t entry)
{
    entry();
    flyos_port_domain_return();
}

/**
 * @brief 在已安装的域栈映射中从栈顶重建独立初始帧。
 *
 * @param[in,out] domain 已冻结入口和栈边界的非空域，调用期间由 SVC 独占。
 * @note 不继承上次调用的寄存器。调用方只能在构帧完成后发布 ACTIVE。
 */
static void domain_build_frame(flyos_domain_t *domain)
{
    uintptr_t frame_end = domain->stack_end & ~(uintptr_t)(FLYOS_STACK_ALIGNMENT - 1U);
    uintptr_t frame_sp  = frame_end - FLYOS_DOMAIN_SOFTWARE_BYTES - FLYOS_DOMAIN_HARDWARE_BYTES;
    uint32_t *software  = (uint32_t *)frame_sp;
    uint32_t *hardware  = (uint32_t *)(frame_sp + FLYOS_DOMAIN_SOFTWARE_BYTES);
    /* 每次调用都清空整数现场。扩展帧同时清空浮点寄存器、FPSCR 和保留字。 */
    integer_clear(software, FLYOS_DOMAIN_SOFTWARE_BYTES + FLYOS_DOMAIN_HARDWARE_BYTES);
    software[FLYOS_SW_EXC_RETURN_INDEX] = FLYOS_DOMAIN_EXC_RETURN;
    hardware[FLYOS_HW_R0_INDEX]         = (uint32_t)(uintptr_t)domain->selected_entry;
    hardware[FLYOS_HW_LR_INDEX]         = (uint32_t)(uintptr_t)flyos_port_domain_return;
    hardware[FLYOS_HW_PC_INDEX]         = (uint32_t)((uintptr_t)domain_entry & ~FLYOS_THUMB_ADDRESS_BIT);
    hardware[FLYOS_HW_XPSR_INDEX]       = FLYOS_FRAME_XPSR_THUMB;
    domain->saved_sp                    = frame_sp;
}

/* --------------------------------------------------------------------------------- */
/* 受限域调用与返回 */
/* --------------------------------------------------------------------------------- */

#if FLYOS_SAFETY_ENABLE
/**
 * @brief 核对调用身份，冻结预算并在可信父线程提交结果。
 *
 * @param[in] domain 由当前父任务绑定的域句柄。
 * @param[in] entry_id 冻结表中的入口标识。
 * @param[in] deadline_us 本次调用的绝对截止时间，单位为微秒。
 * @param[in] isolated 是否启用超时丢弃和后续隔离。
 * @return 正常完成返回 FLYOS_OK，预算不足或丢弃返回 FLYOS_TIMEOUT，隔离或映射不符返回 FLYOS_STATE。
 * @note 所有权、入口或返回现场错误直接进入故障出口。
 */
static flyos_status_t domain_invoke(flyos_domain_t *domain, uint32_t entry_id, uint64_t deadline_us, bool isolated)
#else
/**
 * @brief 按冻结入口执行普通域调用。
 *
 * @param[in] domain 由当前父任务绑定的域句柄。
 * @param[in] entry_id 冻结表中的入口标识。
 * @param[in] deadline_us 本次调用的绝对截止时间，单位为微秒。
 * @return 完成时返回 FLYOS_OK，接纳前过期返回 FLYOS_TIMEOUT。
 * @note 所有权、入口、返回现场错误或接纳后逾期触发保护故障。
 */
flyos_status_t flyos_domain_call(flyos_domain_t *domain, uint32_t entry_id, uint64_t deadline_us)
#endif
{
    if (!flyos_port_thread_valid(true)) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    if (!protection.enabled || !protection.sealed) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    domain_require_owner(domain);
#if FLYOS_SAFETY_ENABLE
    /* 只允许一个私有 RW/XN 窗口。其余映射与共享输出不参与可丢弃调用。 */
    if (domain->quarantined) {
        return FLYOS_STATE;
    }
    if (isolated && domain->region_count != 1U) {
        return FLYOS_STATE;
    }
#endif
    flyos_domain_proc_t entry = domain_resolve_entry(domain, entry_id);

    uint32_t level = flyos_port_enter_critical();
#if FLYOS_SAFETY_ENABLE
    uint32_t raw_before_us = flyos_monitor_counter();
#endif
    uint64_t admitted_us = flyos_clock_sample();
    if (admitted_us >= deadline_us) {
        flyos_port_exit_critical(level);
        return FLYOS_TIMEOUT;
    }
    /* 从接纳到 ENTER 的等待也消耗预算。先冻结入口和期限，最后发布 PREPARED。 */
#if FLYOS_SAFETY_ENABLE
    uint32_t slot         = flyos_current_user_priority();
    uint64_t remaining_us = deadline_us - admitted_us;
    if (isolated && !flyos_domain_has_recovery_time(slot, remaining_us, raw_before_us)) {
        flyos_port_exit_critical(level);
        return FLYOS_TIMEOUT;
    }
    domain->isolated = isolated;
    flyos_domain_set_deadline(slot, remaining_us, raw_before_us);
#endif
    domain->selected_entry = entry;
    domain->deadline_us    = deadline_us;
    domain->phase          = DOMAIN_PREPARED;
    flyos_port_exit_critical(level);

    flyos_port_domain_enter();

    /* 返回父线程后仍在期限内计时，只有可信现场可以提交结果。 */
    level = flyos_port_enter_critical();
    flyos_task_t *owner = flyos_context_owner();
    if (domain->owner != owner || domain->phase != DOMAIN_RETURNING) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    uint32_t control = __get_CONTROL();
    if ((control & FLYOS_CONTROL_THREAD_MASK) != FLYOS_CONTROL_SPSEL) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    domain_require_deadline(domain);

    flyos_status_t result = FLYOS_OK;
#if FLYOS_SAFETY_ENABLE
    if (domain->isolated) {
        bool rejected = domain->quarantined;
        if (!rejected) {
            uint64_t finished_us = flyos_clock_sample();
            rejected             = finished_us >= domain->deadline_us;
        }
        domain->quarantined = flyos_domain_finish_recovery(slot, rejected);
        domain->isolated    = false;
        if (domain->quarantined) {
            result = FLYOS_TIMEOUT;
        }
    } else {
        uint32_t active_slot = flyos_current_user_priority();
        flyos_domain_clear_deadline(active_slot);
    }
#endif
    domain->phase = DOMAIN_IDLE;
    flyos_port_exit_critical(level);
    return result;
}

/* ================================================================================= */
/* 端口启动与调度 */
/* ================================================================================= */

/**
 * @brief 配置异常优先级、栈对齐及 FPU。
 *
 * @note SVC 优先级最高，PendSV 最低，SysTick 可配置在系统调用门限。
 */
void flyos_port_init(void)
{
    flyos_port_stop_tick();
    SCB->ICSR  = SCB_ICSR_PENDSVCLR_Msk | SCB_ICSR_PENDSTCLR_Msk;
    SCB->CCR  |= SCB_CCR_STKALIGN_Msk;
    NVIC_SetPriorityGrouping(FLYOS_PORT_PRIORITY_GROUPING);
    NVIC_SetPriority(PendSV_IRQn, FLYOS_KERNEL_PRIORITY);
#if FLYOS_TICK_AT_SYSCALL_PRIORITY
    NVIC_SetPriority(SysTick_IRQn, FLYOS_MAX_SYSCALL_PRIORITY >> FLYOS_PRIORITY_SHIFT);
#else
    NVIC_SetPriority(SysTick_IRQn, FLYOS_KERNEL_PRIORITY);
#endif
    NVIC_SetPriority(SVCall_IRQn, 0U);
#if FLYOS_FPU_ENABLE
    /* 开放 CP10/CP11，在配置浮点现场保存方式前完成屏障同步。 */
    SCB->CPACR |= FLYOS_FPU_CPACR_MASK;
    __DSB();
    __ISB();
#if FLYOS_EAGER_FP && __CORTEX_M == 7U
    /* 关闭惰性保存，发生浮点上下文压栈时立即保存低浮点寄存器。 */
    FPU->FPCCR = (FPU->FPCCR | FPU_FPCCR_ASPEN_Msk) & ~FPU_FPCCR_LSPEN_Msk;
    __DSB();
    __ISB();
#else
    /* 惰性保存先预留扩展帧，实际需要时才写入低浮点寄存器。 */
    FPU->FPCCR |= FPU_FPCCR_ASPEN_Msk | FPU_FPCCR_LSPEN_Msk;
#endif
#endif
    critical_nesting = 0U;
}

/**
 * @brief 初始化异常优先级前停止 SysTick。
 */
void flyos_port_stop_tick(void)
{
    SysTick->CTRL = 0U;
}

/**
 * @brief 校验启动现场、时钟及保护底图，成功后预装 SysTick 重载值。
 *
 * @return true 为重载值已预装，保护模式下底图已封存。
 */
bool flyos_port_start_ready(void)
{
    bool thread_valid = flyos_port_thread_valid(true);
    if (!thread_valid) {
        return false;
    }
    flyos_context_t *context = flyos_context_current();
    if (context == NULL) {
        return false;
    }
    if (!frame_saved_valid(context->saved_sp, context->stack_begin, context->stack_end)) {
        return false;
    }
    uint32_t clock_hz = flyos_port_get_cpu_clock_hz();
    uint32_t cycles   = clock_hz / FLYOS_TICK_RATE_HZ;
    if (cycles < FLYOS_SYSTICK_MIN_CYCLES || clock_hz % FLYOS_TICK_RATE_HZ != 0U) {
        return false;
    }
    if (cycles - 1U > SysTick_LOAD_RELOAD_Msk) {
        return false;
    }
    if (protection.enabled) {
        bool ready = protection.layout.ready();
        if (!ready) {
            return false;
        }
        if (!mpu_seal_baseline()) {
            return false;
        }
    }
    SysTick->LOAD = cycles - 1U;
    return true;
}

/**
 * @brief 屏蔽调度异常、清除挂起并进入首任务汇编入口。
 *
 * @note 汇编开放全局 IRQ 后，高于 BASEPRI 阈值的中断和 START SVC 可执行。
 */
void flyos_port_start_scheduler(void)
{
    __disable_irq();
    __set_BASEPRI(FLYOS_MAX_SYSCALL_PRIORITY);
    SCB->ICSR = SCB_ICSR_PENDSVCLR_Msk | SCB_ICSR_PENDSTCLR_Msk;
    flyos_port_start_first_task();
}

/**
 * @brief START SVC 采样周期基准后清零计数并启动 SysTick。
 */
void flyos_port_start_tick(void)
{
    SysTick->VAL  = 0U;
    SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_TICKINT_Msk | SysTick_CTRL_ENABLE_Msk;
}

/**
 * @brief 在空闲任务的特权线程上下文等待中断。
 */
#if defined(__arm__)
/* ARM 时序台架可覆盖 WFI。保留调用边界，避免跨文件优化提前内联默认实现。 */
__attribute__((weak, noinline))
#endif
void flyos_port_idle(void)
{
    __DSB();
    __WFI();
}

/* --------------------------------------------------------------------------------- */
/* 栈与保护配置 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 构造初始软件帧与硬件帧，保留保护字。
 *
 * @param[in,out] stack_buffer 独占永久栈，8 字节对齐。
 * @param[in] stack_size 至少 256 字节且 8 的倍数。
 * @param[in] entry 非空任务入口，不得返回。
 * @param[in] param 永久任务上下文，允许为空。
 * @return 初始软件 SP，参数无效时返回 0。
 */
uintptr_t flyos_port_init_stack(void *stack_buffer, size_t stack_size, flyos_task_proc_t entry, void *param)
{
    if (stack_buffer == NULL || entry == NULL) {
        return 0U;
    }
    if (stack_size < FLYOS_MIN_STACK_SIZE || stack_size % FLYOS_STACK_ALIGNMENT != 0U) {
        return 0U;
    }
    uintptr_t base = (uintptr_t)stack_buffer;
    if (base % FLYOS_STACK_ALIGNMENT != 0U || stack_size > UINTPTR_MAX - base) {
        return 0U;
    }
    /* 软件帧先保存 R4 至 R11 和 EXC_RETURN。重复字节便于调试时识别寄存器。 */
    uint32_t initial_frame[FLYOS_INITIAL_FRAME_WORDS] = {
        UINT32_C(0x04040404),
        UINT32_C(0x05050505),
        UINT32_C(0x06060606),
        UINT32_C(0x07070707),
        UINT32_C(0x08080808),
        UINT32_C(0x09090909),
        UINT32_C(0x10101010),
        UINT32_C(0x11111111),
        FLYOS_INITIAL_RETURN,

        /* 扩展帧在两段整数现场之间预留 S16 至 S31，所有浮点寄存器初值为零。 */
        [FLYOS_INITIAL_SOFTWARE_BYTES / sizeof(uint32_t)] = (uint32_t)(uintptr_t)param,
        UINT32_C(0x01010101),
        UINT32_C(0x02020202),
        UINT32_C(0x03030303),
        UINT32_C(0x12121212),
        (uint32_t)(uintptr_t)flyos_port_context_fault,
        (uint32_t)((uintptr_t)entry & ~FLYOS_THUMB_ADDRESS_BIT),
        FLYOS_FRAME_XPSR_THUMB,
    };
    uintptr_t top      = (base + stack_size - sizeof(uint32_t)) & ~(uintptr_t)(FLYOS_STACK_ALIGNMENT - 1U);
    uintptr_t saved_sp = top - sizeof(initial_frame);
    integer_copy((void *)saved_sp, initial_frame, sizeof(initial_frame));
    return saved_sp;
}

/**
 * @brief 冻结保护布局及回调配置。
 *
 * @param[in] config 内核已复制的非空启动描述。
 * @return true 为配置已冻结，失败不发布本次配置。
 */
bool flyos_port_configure(const flyos_kernel_config_t *config)
{
    const flyos_protection_config_t *layout = config->protection;
    if (layout != NULL) {
        uint32_t regions = (MPU->TYPE >> FLYOS_MPU_DREGION_SHIFT) & FLYOS_MPU_DREGION_MASK;
#ifdef PORT_FAULT_CALLBACK
        if (config->fault == NULL) {
            return false;
        }
#endif
        if (layout->ready == NULL || regions != FLYOS_PORT_MPU_REGIONS) {
            return false;
        }
        if (layout->expected_regions != regions) {
            return false;
        }

        /* 动态槽必须连续，最后一槽由栈保护独占。 */
        if (layout->domain_region_count == 0U ||
            layout->domain_region_count > FLYOS_MAX_DOMAIN_REGIONS) {
            return false;
        }
        if (layout->domain_region_first >= regions) {
            return false;
        }
#ifdef FLYOS_MPU_DOMAIN_SLOT
        if (layout->domain_region_first != FLYOS_MPU_DOMAIN_SLOT ||
            layout->domain_region_count != 1U) {
            return false;
        }
#endif
        uint32_t domain_end = (uint32_t)layout->domain_region_first + layout->domain_region_count;
        if (layout->stack_guard_region != regions - 1U || domain_end > layout->stack_guard_region) {
            return false;
        }

        const flyos_memory_range_t *msp = &layout->msp_stack;
        if (msp->begin >= msp->end || msp->begin % FLYOS_STACK_ALIGNMENT != 0U) {
            return false;
        }
        if (msp->end % FLYOS_STACK_ALIGNMENT != 0U ||
            msp->end - msp->begin < FLYOS_FRAME_MAX_BYTES) {
            return false;
        }
        uintptr_t idle_end = (uintptr_t)config->idle_stack_buffer + config->idle_stack_size;
        if (ranges_overlap((uintptr_t)config->idle_guard_buffer, idle_end, msp->begin, msp->end)) {
            return false;
        }

        if (!range_table_valid(layout->executable, layout->executable_count)) {
            return false;
        }
        if (layout->allowed_count != 0U &&
            !range_table_valid(layout->allowed, layout->allowed_count)) {
            return false;
        }
        if (!range_table_valid(layout->forbidden, layout->forbidden_count)) {
            return false;
        }
        if (config->idle_guard_buffer == NULL || config->idle_guard_size == 0U) {
            return false;
        }

        /* 三张表都通过后才复制，运行期只引用特权内存。 */
        protection.layout = *layout;
        integer_copy(protection.executable, layout->executable,
                     layout->executable_count * sizeof(*layout->executable));
        if (layout->allowed_count != 0U) {
            integer_copy(protection.allowed, layout->allowed, layout->allowed_count * sizeof(*layout->allowed));
        }
        integer_copy(protection.forbidden, layout->forbidden,
                     layout->forbidden_count * sizeof(*layout->forbidden));
        protection.layout.executable = protection.executable;
        protection.layout.allowed    = protection.allowed;
        protection.layout.forbidden  = protection.forbidden;
        protection.enabled           = true;
    }
#ifdef PORT_FAULT_CALLBACK
    protection.fault = config->fault;
#endif
    return true;
}

/**
 * @brief 检查永久栈、guard 几何及存储冲突。
 *
 * @param[in] stack 永久独占栈。
 * @param[in] bytes 完整栈字节数，满足最小值及对齐。
 * @param[in] guard 可选前置 guard，须紧贴栈且符合 MPU 几何。
 * @param[in] guard_bytes guard 字节数。
 * @return true 为栈布局合法且无存储冲突。
 */
bool flyos_port_stack_valid(const void *stack, size_t bytes, const void *guard, size_t guard_bytes)
{
    uintptr_t base = (uintptr_t)stack;
    if (stack == NULL || bytes < FLYOS_MIN_STACK_SIZE) {
        return false;
    }
    if (base % FLYOS_STACK_ALIGNMENT != 0U || bytes % FLYOS_STACK_ALIGNMENT != 0U) {
        return false;
    }
    if (bytes > UINTPTR_MAX - base) {
        return false;
    }
    uintptr_t low = guard_bytes <= base ? base - guard_bytes : 0U;
    uintptr_t end = base + bytes;
    if (low == 0U || overlaps_kernel_storage(low, end)) {
        return false;
    }
    if (guard == NULL && guard_bytes == 0U) {
        return !protection.enabled;
    }
    return (uintptr_t)guard == low && mpu_geometry_valid(low, guard_bytes);
}

/* --------------------------------------------------------------------------------- */
/* 临界区与切换请求 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 检查特权线程和阻塞所需的中断状态。
 *
 * @param[in] can_block 是否必须允许调度中断推进。
 * @return true 为特权线程及屏蔽状态满足要求。
 */
bool flyos_port_thread_valid(bool can_block)
{
    uint32_t exception = __get_IPSR();
    uint32_t control   = __get_CONTROL();
    if (exception != 0U || (control & FLYOS_CONTROL_NPRIV) != 0U) {
        return false;
    }
    if (can_block) {
        uint32_t primask   = __get_PRIMASK();
        uint32_t basepri   = __get_BASEPRI();
        uint32_t faultmask = __get_FAULTMASK();
        if (primask != 0U || basepri != 0U) {
            return false;
        }
        if (faultmask != 0U || critical_nesting != 0U) {
            return false;
        }
    }
    return true;
}

/**
 * @brief 核对调用者的特权或中断优先级，再建立调度临界区。
 *
 * @return 配对退出所需的原 BASEPRI。非法调用触发上下文故障。
 */
uint32_t flyos_port_enter_critical(void)
{
    if (!caller_allowed()) {
        flyos_port_context_fault();
    }
    return enter_critical();
}

/**
 * @brief 配对恢复 BASEPRI，保留外层屏蔽。
 *
 * @param[in] level 配对入口返回的 BASEPRI。
 */
void flyos_port_exit_critical(uint32_t level)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (critical_nesting == 0U) {
        flyos_port_context_fault();
    }
    critical_nesting--;
    __set_BASEPRI(level);
    __DSB();
    __ISB();
    __set_PRIMASK(primask);
}

/**
 * @brief 检查节拍异常的抢占优先级，决定是否需要软件屏蔽。
 *
 * @return 硬件提供互斥时返回 TICK_PRIORITY_LOCK，否则返回原 BASEPRI。非法上下文触发故障。
 */
uint32_t flyos_port_enter_tick(void)
{
    uint32_t exception = __get_IPSR();
#if FLYOS_TICK_AT_SYSCALL_PRIORITY
    /* 分组必须全部使用抢占位。此时允许调用内核的中断都不能抢占 SysTick。 */
    if (exception == FLYOS_SYSTICK_EXCEPTION) {
        if (NVIC_GetPriorityGrouping() != FLYOS_PORT_PRIORITY_GROUPING ||
            NVIC_GetPriority(SysTick_IRQn) != (FLYOS_MAX_SYSCALL_PRIORITY >> FLYOS_PRIORITY_SHIFT)) {
            flyos_port_context_fault();
        }
        return TICK_PRIORITY_LOCK;
    }
#endif
    if (!exception_allowed(exception)) {
        flyos_port_context_fault();
    }
    return enter_critical();
}

/**
 * @brief 恢复调度前先挂起切换请求，硬件互斥由异常返回自动解除。
 *
 * @param[in] level 同一次 flyos_port_enter_tick() 返回的屏蔽值或硬件互斥标记。
 * @param[in] reschedule 为 true 时挂起 PendSV。
 */
void flyos_port_exit_tick(uint32_t level, bool reschedule)
{
    if (reschedule) {
        SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
    }
#if FLYOS_TICK_AT_SYSCALL_PRIORITY
    if (level == TICK_PRIORITY_LOCK) {
        __DSB();
        return;
    }
#endif
    flyos_port_exit_critical(level);
}

/**
 * @brief 为已核对身份的调用者挂起 PendSV，屏障保证请求在后续指令前生效。
 */
void flyos_port_pend_switch(void)
{
    SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
    __DSB();
    __ISB();
}

/**
 * @brief 挂起 PendSV，请求任务切换。
 */
void flyos_port_yield(void)
{
    if (!caller_allowed()) {
        flyos_port_context_fault();
    }
    flyos_port_pend_switch();
}

/* --------------------------------------------------------------------------------- */
/* 域状态与期限检查 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 查询 owner 是否处于 ACTIVE，包含被抢占状态。
 *
 * @param[in] owner 已经串行化访问的可信任务身份。
 * @return true 为 owner 的域处于 ACTIVE，包含被抢占状态。
 */
bool flyos_port_domain_active(const flyos_task_t *owner)
{
    const flyos_domain_t *domain = domain_for_owner(owner);
    return domain != NULL && domain->phase == DOMAIN_ACTIVE;
}

/**
 * @brief 检查全部已接纳且尚未提交完成的域调用，包括可信收尾。
 *
 * @note 普通域逾期立即报错。可丢弃域执行中请求 PendSV，返回阶段由父线程判定。
 */
void flyos_port_domains_check(void)
{
    if (protection.domain_count == 0U) {
        return;
    }
    uint64_t now_us = flyos_clock_sample();
    for (size_t index = 0U; index < protection.domain_count; index++) {
        const flyos_domain_t *domain = &domain_pool[index];
        if (domain->phase == DOMAIN_IDLE || now_us < domain->deadline_us) {
            continue;
        }
#if FLYOS_SAFETY_ENABLE
        /* 仅 ACTIVE 有可恢复的父帧。RETURNING 已回到可信路径，由父线程判定超时。 */
        if (domain->isolated && domain->phase == DOMAIN_ACTIVE) {
            flyos_port_pend_switch();
            continue;
        }
        if (domain->isolated && domain->phase == DOMAIN_RETURNING) {
            continue;
        }
#endif
        flyos_port_protection_fault(FLYOS_FAULT_TIMEOUT);
    }
}

/* ================================================================================= */
/* 异常入口与现场交接 */
/* ================================================================================= */

/**
 * @brief 校验旧 PSP 的完整保存空间。
 *
 * @param[in] sp 旧 PSP 硬件帧地址。
 * @param[in] exc_return 硬件建立的异常返回值。
 * @return 普通任务返回保存 SP 的地址。已绑定域时返回 NULL，汇编保存后须由端口复核归属。
 */
uintptr_t *flyos_port_context_validate(uintptr_t sp, uint32_t exc_return)
{
    flyos_context_t *context = flyos_context_current();
    if (context == NULL) {
        flyos_port_context_fault();
    }
    flyos_domain_t *domain = context->domain;
    if (__builtin_expect(domain == NULL, 1)) {
        if (!frame_save_valid(sp, exc_return, context->stack_begin, context->stack_end)) {
            flyos_port_frame_fault();
        }
        return &context->saved_sp;
    }

    /* 域可能正在运行，也可能已交回父栈。保存时仍须按阶段确认归属。 */
    uintptr_t       begin  = context->stack_begin;
    uintptr_t       end    = context->stack_end;
    if (domain->phase != DOMAIN_IDLE) {
        domain_require_deadline(domain);
    }
    if (domain->phase == DOMAIN_ACTIVE) {
        domain_require_frame_format(exc_return);
        begin = domain->stack_begin;
        end   = domain->stack_end;
    }
    if (!frame_save_valid(sp, exc_return, begin, end)) {
        flyos_port_frame_fault();
    }
    return NULL;
}

/**
 * @brief 保存当前身份的 SP，域现场与父现场分开。
 *
 * @param[in] saved_sp 汇编已完成整数及条件 FP 保存的软件 SP。
 */
void flyos_port_context_save(uintptr_t saved_sp)
{
    flyos_context_t *context = flyos_context_current();
    if (context == NULL) {
        flyos_port_context_fault();
    }
    flyos_domain_t *domain = context->domain;
    if (domain != NULL && domain->phase == DOMAIN_ACTIVE) {
        if (!frame_saved_valid(saved_sp, domain->stack_begin, domain->stack_end)) {
            flyos_port_frame_fault();
        }
        domain_require_frame_format(((const uint32_t *)saved_sp)[FLYOS_SW_EXC_RETURN_INDEX]);
        domain->saved_sp = saved_sp;
    } else {
        if (!frame_saved_valid(saved_sp, context->stack_begin, context->stack_end)) {
            flyos_port_frame_fault();
        }
        context->saved_sp = saved_sp;
    }
}

/**
 * @brief 安装可信映射，校验目标帧后交出 SP。
 *
 * @param[in] context 调度器选中的可信父现场。域处于 ACTIVE 时改为恢复域栈。
 * @return 目标软件帧起点。帧或映射无效时进入故障出口。
 */
uintptr_t flyos_port_context_select(flyos_context_t *context)
{
    if (context == NULL) {
        flyos_port_context_fault();
    }
    flyos_domain_t *domain = context->domain;
    if (domain != NULL && domain->phase != DOMAIN_IDLE) {
        domain_require_deadline(domain);
    }
#if FLYOS_SAFETY_ENABLE
    /* 调度器选中被抢占的 owner 后才能改变其生命周期，不恢复逾期域。 */
    if (domain != NULL && domain->isolated) {
        if (domain_recovery_due(domain)) {
            domain_restore_parent(domain, context, true);
        }
    }
#endif
    /* 映射仅取可信冻结描述，目标域栈可能只在该运行窗口中可访问。 */
    const flyos_domain_t *active = domain != NULL && domain->phase == DOMAIN_ACTIVE ? domain : NULL;
    mpu_select(active, context);
    return context_restore(context, active);
}

/* --------------------------------------------------------------------------------- */
/* 固定 SVC 校验与分派 */
/* --------------------------------------------------------------------------------- */

/**
 * @brief 校验 SVC 帧、固定来源与域阶段。
 *
 * @param[in] sp 硬件异常帧起点，先确定归属范围再访问。
 * @param[in] exc_return 硬件提供的异常返回编码。
 * @return 已校验的内部动作编号，非法帧、来源或阶段不返回。
 */
uint32_t flyos_port_svc_prepare(uintptr_t sp, uint32_t exc_return)
{
    bool            psp    = (exc_return & FLYOS_EXC_RETURN_STACK_PSP) != 0U;
    flyos_domain_t *domain = NULL;
    uintptr_t       begin;
    uintptr_t       end;
    /* 按 EXC_RETURN 和域阶段选择可信栈边界。 */
    if (psp) {
        flyos_context_t *context = flyos_context_current();
        if (!first_svc_done || context == NULL) {
            flyos_port_context_fault();
        }
        begin               = context->stack_begin;
        end                 = context->stack_end;
        flyos_task_t *owner = flyos_context_owner();
        domain              = domain_for_owner(owner);
        if (domain != NULL && domain->phase == DOMAIN_ACTIVE) {
            begin = domain->stack_begin;
            end   = domain->stack_end;
        }
    } else if (protection.enabled) {
        begin = protection.layout.msp_stack.begin;
        end   = protection.layout.msp_stack.end;
    } else {
        uintptr_t initial_msp = ((const uint32_t *)(uintptr_t)SCB->VTOR)[0];
        if (initial_msp < FLYOS_FRAME_EXTENDED_BYTES + sizeof(uint32_t)) {
            flyos_port_frame_fault();
        }
        begin = initial_msp - FLYOS_FRAME_EXTENDED_BYTES - sizeof(uint32_t);
        end   = initial_msp;
    }
    /* PREPARED 的 ENTER 即将保存可信父寄存器，额外校验软件压栈空间，其他动作只需硬件帧。 */
    bool save_parent = false;
    if (psp && domain != NULL) {
        save_parent = domain->phase == DOMAIN_PREPARED;
    }
    bool valid;
    if (save_parent) {
        valid = frame_save_valid(sp, exc_return, begin, end);
    } else if (sp < begin || sp > end) {
        valid = false;
    } else {
        valid = frame_hardware_valid(sp, exc_return, end - sp, psp);
    }
    if (!valid) {
        flyos_port_frame_fault();
    }
    if (domain != NULL && domain->phase == DOMAIN_ACTIVE) {
        domain_require_frame_format(exc_return);
    }
    uintptr_t pc          = ((const uint32_t *)sp)[FLYOS_HW_PC_INDEX];
    uint16_t  instruction = svc_read_instruction(pc);
    /* 同一 SVC 编码出现在别处也不接纳，START 只接受未启动的特权 MSP 固定续址。 */
    if (instruction == FLYOS_SVC_START) {
        if (psp || first_svc_done) {
            flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
        }
        uint32_t  control   = __get_CONTROL();
        uintptr_t resume_pc = (uintptr_t)flyos_port_start_resume & ~FLYOS_THUMB_ADDRESS_BIT;
        if ((control & FLYOS_CONTROL_NPRIV) != 0U || pc != resume_pc) {
            flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
        }
        first_svc_done = true;
        return FLYOS_ACTION_START;
    }
    if (!psp || !protection.enabled) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    if (domain == NULL) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    /* ENTER 要求可信 PREPARED，RETURN 要求非特权 ACTIVE，二者都消耗原绝对截止。 */
    if (instruction == FLYOS_SVC_ENTER) {
        if (domain->phase != DOMAIN_PREPARED) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        uint32_t  control   = __get_CONTROL();
        uintptr_t resume_pc = (uintptr_t)flyos_port_domain_enter_resume & ~FLYOS_THUMB_ADDRESS_BIT;
        if ((control & FLYOS_CONTROL_NPRIV) != 0U || pc != resume_pc) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        domain_require_deadline(domain);
        return FLYOS_ACTION_ENTER;
    }
    if (instruction == FLYOS_SVC_RETURN) {
        if (domain->phase != DOMAIN_ACTIVE) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        uint32_t  control   = __get_CONTROL();
        uintptr_t resume_pc = (uintptr_t)flyos_port_domain_return_resume & ~FLYOS_THUMB_ADDRESS_BIT;
        if ((control & FLYOS_CONTROL_NPRIV) == 0U || pc != resume_pc) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        domain_require_deadline(domain);
        return FLYOS_ACTION_RETURN;
    }
    flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
}

/**
 * @brief 分派 START/ENTER/RETURN 并选择目标现场。
 *
 * @param[in] saved_sp ENTER 的已保存父 SP，其他动作不使用。
 * @param[in] action flyos_port_svc_prepare() 返回的动作编号。
 * @return 完成权限安装与帧校验的目标软件 SP，失败不返回。
 */
uintptr_t flyos_port_svc_dispatch(uintptr_t saved_sp, uint32_t action)
{
    flyos_context_t *context = flyos_context_current();
    if (context == NULL) {
        flyos_port_context_fault();
    }
    flyos_domain_t *domain = context->domain;
    if (action == FLYOS_ACTION_ENTER) {
        if (domain == NULL || domain->phase != DOMAIN_PREPARED) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        if (!frame_saved_valid(saved_sp, context->stack_begin, context->stack_end)) {
            flyos_port_frame_fault();
        }
        domain_require_deadline(domain);
        context->saved_sp = saved_sp;
        domain->parent_sp = saved_sp;
#if FLYOS_SAFETY_ENABLE
        /* 以父帧交接为界。安装映射和构建域帧期间到期仍可丢弃。 */
        uint32_t parent_saved_us = domain->isolated ? flyos_monitor_counter() : 0U;
#endif
        /* 新域栈不必永久出现在静态底图中，构帧之前先安装其已冻结的合法窗口。 */
        mpu_select(domain, context);
        domain_build_frame(domain);
        domain->phase = DOMAIN_ACTIVE;
#if FLYOS_SAFETY_ENABLE
        if (domain->isolated) {
            uint32_t slot = flyos_current_user_priority();
            flyos_domain_allow_recovery(slot, parent_saved_us);
            /* 监督已判超时就直接收回。交付前最后一次采样也必须决定返回哪一帧。 */
            bool discard = domain_recovery_due(domain);
            if (!discard) {
                uint64_t handoff_us = flyos_clock_sample();
                discard             = handoff_us >= domain->deadline_us;
            }
            if (discard) {
                domain_restore_parent(domain, context, true);
                return flyos_port_context_select(flyos_context_current());
            }
            return context_restore(context, domain);
        }
#endif
        domain_require_deadline(domain);
        return context_restore(context, domain);
    } else if (action == FLYOS_ACTION_RETURN) {
        if (domain == NULL || domain->phase != DOMAIN_ACTIVE) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        if (domain->parent_sp == 0U) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        domain_require_deadline(domain);
        /* 恢复 ENTER 保存的父帧。tick 继续监督已接纳的调用。 */
        domain_restore_parent(domain, context, false);
    } else {
        if (action != FLYOS_ACTION_START || !first_svc_done) {
            flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
        }
        flyos_context_start();
    }
    return flyos_port_context_select(flyos_context_current());
}

/* --------------------------------------------------------------------------------- */
/* 故障出口 */
/* --------------------------------------------------------------------------------- */

#ifdef PORT_FAULT_CALLBACK
/**
 * @brief 关闭 IRQ，调用项目策略后永久停止。
 *
 * @param[in] reason 故障类别。
 */
void flyos_port_protection_fault(flyos_fault_reason_t reason)
{
    __disable_irq();
    if (protection.fault != NULL) {
        protection.fault(reason);
    }
    for (;;) {
    }
}

/**
 * @brief 报告非法调用环境、调度状态或非预期返回。
 */
void flyos_port_context_fault(void)
{
    flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
}

/**
 * @brief 报告不可恢复的栈或异常帧错误。
 */
void flyos_port_frame_fault(void)
{
    flyos_port_protection_fault(FLYOS_FAULT_FRAME);
}
#endif

/* ================================================================================= */
/* 受限域应用接口 */
/* ================================================================================= */

/**
 * @brief 串行冻结当前 owner 的域配置。
 *
 * @param[in] config 调用期间稳定的域描述，资源须永久有效。
 * @param[out] out 非空句柄输出，失败保持原值。
 * @return OK 成功，INVALID 配置错误，STATE 为上下文或容量拒绝。
 */
flyos_status_t flyos_domain_bind(const flyos_domain_config_t *config, flyos_domain_t **out)
{
    if (!flyos_port_thread_valid(true)) {
        return FLYOS_STATE;
    }
    uint32_t       level  = flyos_port_enter_critical();
    flyos_status_t result = domain_bind_locked(config, out);
    flyos_port_exit_critical(level);
    return result;
}

#if FLYOS_SAFETY_ENABLE
/**
 * @brief 普通域从接纳到父任务提交均按硬截止处理。
 *
 * @param[in] domain 当前父任务绑定的域，身份不符触发故障。
 * @param[in] entry_id 绑定时登记的入口标识。
 * @param[in] deadline_us 单调时钟上的绝对截止，单位为微秒。
 * @return 成功为 FLYOS_OK，接纳前过期为 FLYOS_TIMEOUT，域已封锁为 FLYOS_STATE。接纳后超时触发故障。
 */
flyos_status_t flyos_domain_call(flyos_domain_t *domain, uint32_t entry_id, uint64_t deadline_us)
{
    return domain_invoke(domain, entry_id, deadline_us, false);
}

/**
 * @brief 调用可丢弃域，直到可信父线程完成收尾。
 *
 * @param[in] domain 由当前父任务绑定的域句柄。
 * @param[in] entry_id 冻结表中的入口标识。
 * @param[in] deadline_us 本次调用的绝对截止时间，单位为微秒。
 * @return 按时完成返回 FLYOS_OK，接纳前拒绝预算或超时丢弃返回 FLYOS_TIMEOUT。
 *         已封锁或窗口数不符返回 FLYOS_STATE。尚无可信父现场时的已接纳超时不会返回。
 */
flyos_status_t flyos_domain_call_isolated(flyos_domain_t *domain, uint32_t entry_id, uint64_t deadline_us)
{
    return domain_invoke(domain, entry_id, deadline_us, true);
}
#endif
