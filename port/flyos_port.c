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

/*===========================================================================
 * 设备能力与编译期校验
 *===========================================================================*/

#if __NVIC_PRIO_BITS != FLYOS_PORT_NVIC_PRIORITY_BITS
#error "NVIC priority width does not match the device"
#endif
#if FLYOS_FPU_ENABLE && (!defined(__FPU_PRESENT) || __FPU_PRESENT != 1)
#error "FLYOS_FPU_ENABLE requires an FPU-capable device"
#endif
#if !defined(__MPU_PRESENT) || __MPU_PRESENT != 1
#error "These S32K34x/STM32F4 ports require a CMSIS MPU-capable device"
#endif

static_assert(FLYOS_FRAME_MAX_BYTES >= 36U + 64U + 104U + 4U, "Preserve complete worst FP frame");
static_assert(FLYOS_MAX_DOMAIN_REGIONS < FLYOS_PORT_MPU_REGIONS, "Reserve a separate MPU slot for the stack guard");

/*===========================================================================
 * 异常返回与保护常量
 *===========================================================================*/

#define FLYOS_EXC_RETURN_PSP   UINT32_C(0xFFFFFFFD)
#define FLYOS_EXC_RETURN_MSP   UINT32_C(0xFFFFFFF9)
#define FLYOS_EXC_RETURN_BASIC UINT32_C(0x10)
#define FLYOS_XPSR_ALIGNMENT   UINT32_C(0x200)

#define FLYOS_ACTION_START         0U
#define FLYOS_ACTION_ENTER         1U
#define FLYOS_ACTION_RETURN        2U
#define FLYOS_MPU_ENABLE           UINT32_C(1)
#define FLYOS_MPU_PRIVDEFENA       UINT32_C(4)
#define FLYOS_MPU_XN               UINT32_C(0x10000000)
#define FLYOS_MPU_NORMAL_SHAREABLE UINT32_C(0x000C0000)
#define FLYOS_MPU_AP_RW            UINT32_C(0x03000000)
#define FLYOS_MPU_AP_RO            UINT32_C(0x06000000)
#define FLYOS_SVC_START            UINT16_C(0xDFFF)
#define FLYOS_SVC_ENTER            UINT16_C(0xDFFE)
#define FLYOS_SVC_RETURN           UINT16_C(0xDFFD)
#define FLYOS_DEVICE_START         UINT32_C(0x40000000)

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

/*===========================================================================
 * 受限域与保护状态类型
 *===========================================================================*/

typedef struct {
    uint32_t base;       /* 去掉 RBAR 选择位的区域基址。 */
    uint32_t attributes; /* 完整 RASR 属性，0 表示禁用。 */
} flyos_mpu_region_t;    /* MPU 区域快照。 */

typedef enum {
    DOMAIN_IDLE,     /* 绑定完成，等待 owner 接纳调用。 */
    DOMAIN_PREPARED, /* 已接纳绝对截止，等待固定 ENTER SVC。 */
    DOMAIN_ACTIVE,   /* 非特权域执行，可被其他 owner 抢占。 */
    DOMAIN_RETURNING /* 已恢复可信父任务，截止预算持续到父线程提交收尾。 */
} domain_phase_t;    /* 受限域执行阶段。 */

struct flyos_domain {
    flyos_task_t         *owner;                             /* 取当前可信任务，不来自描述或SVC参数。 */
    domain_phase_t        phase;                             /* 唯一生命周期阶段。 */
    uintptr_t             stack_begin;                       /* 独立域可用栈左边界。 */
    uintptr_t             stack_end;                         /* 域可用栈开终点。 */
    uintptr_t             guard_base;                        /* 紧贴域栈之前的guard。 */
    size_t                guard_size;                        /* guard精确字节数。 */
    uintptr_t             saved_sp;                          /* 独立域保存SP，不能覆盖可信父SP。 */
    uintptr_t             parent_sp;                         /* ENTER时保护冻结的可信父现场。 */
    uint64_t              deadline_us;                       /* 接纳时一次写入，不续期。 */
    flyos_domain_proc_t   selected_entry;                    /* 从冻结表选出的入口。 */
    flyos_domain_entry_t  entries[FLYOS_MAX_DOMAIN_ENTRIES]; /* 冻结入口表。 */
    size_t                entry_count;                       /* 固定容量内有效条目数。 */
    flyos_region_config_t regions[FLYOS_MAX_DOMAIN_REGIONS]; /* 冻结区域表。 */
    size_t                region_count;                      /* 不超过项目运行槽预算。 */
}; /* 受限域控制块。 */

typedef struct {
    flyos_protection_config_t layout;                              /* 指针重定向到本结构内冻结数组。 */
    flyos_memory_range_t      executable[FLYOS_MAX_MEMORY_RANGES]; /* 可信代码范围。 */
    flyos_memory_range_t      allowed[FLYOS_MAX_MEMORY_RANGES];    /* 可映射集合。 */
    flyos_memory_range_t      forbidden[FLYOS_MAX_MEMORY_RANGES];  /* 禁止集合。 */
    flyos_now_us_t            now_us;                              /* 项目直接时钟回调。 */
    flyos_fault_t             fault;                               /* 项目故障策略。 */
    flyos_mpu_region_t        baseline[FLYOS_PORT_MPU_REGIONS];    /* start 封存的静态槽快照。 */
    uint32_t                  baseline_control;                    /* start时MPU启用策略。 */
    size_t                    domain_count;                        /* 已绑定永久身份数量。 */
    bool                      enabled;                             /* init选定保护模式。 */
    bool                      sealed;                              /* start成功冻结底图。 */
} protection_state_t;                                              /* 特权保护状态。 */

/*===========================================================================
 * 端口私有状态
 *===========================================================================*/

static bool               first_svc_done __attribute__((section(".bss.flyos_privileged")));
static protection_state_t protection __attribute__((section(".bss.flyos_privileged")));
static flyos_domain_t     domain_pool[FLYOS_MAX_DOMAINS] __attribute__((section(".bss.flyos_privileged")));

/*===========================================================================
 * 内部函数：整数内存访问
 *===========================================================================*/

/**
 * @brief 逐字节复制，避免外部库引入 FP 指令。
 * @param[out] destination 至少 bytes 字节的可写目标。
 * @param[in] source 至少 bytes 字节的稳定源，与目标不重叠。
 * @param[in] bytes 已校验的复制字节数。
 */
static void integer_copy(void *destination, const void *source, size_t bytes)
{
    volatile uint8_t       *out = destination;
    const volatile uint8_t *in  = source;
    for (size_t index = 0U; index < bytes; index++) {
        out[index] = in[index];
    }
}

/**
 * @brief 逐字节清零，避免外部库引入 FP 指令。
 * @param[out] destination 已校验且容量足够的可写目标。
 * @param[in] bytes 清零字节数。
 */
static void integer_clear(void *destination, size_t bytes)
{
    volatile uint8_t *out = destination;
    for (size_t index = 0U; index < bytes; index++) {
        out[index] = 0U;
    }
}

/*===========================================================================
 * 内部函数：完整异常帧校验
 *===========================================================================*/

/**
 * @brief 检查帧范围，避免地址加法回绕。
 *
 * @param[in] address 现场起点。
 * @param[in] bytes 所需字节数。
 * @param[in] begin 栈左边界。
 * @param[in] end 栈右边界。
 * @return true 为所需字节位于半开范围内。
 */
static bool frame_range_valid(uintptr_t address, size_t bytes, uintptr_t begin, uintptr_t end)
{
    if (begin > end || address < begin) {
        return false;
    }
    return address <= end && bytes <= end - address;
}

/**
 * @brief 校验硬件帧、返回编码与对齐补字。
 *
 * @param[in] sp 8字节对齐的硬件帧地址。
 * @param[in] exc_return 线程异常返回编码。
 * @param[in] begin 栈左边界。
 * @param[in] end 栈右边界。
 * @param[in] psp true要求PSP，false要求MSP。
 * @return true 为返回编码、完整帧范围及 xPSR 有效。
 */
static bool frame_hardware_valid(uintptr_t sp, uint32_t exc_return, uintptr_t begin, uintptr_t end, bool psp)
{
    uint32_t basic_return = psp ? FLYOS_EXC_RETURN_PSP : FLYOS_EXC_RETURN_MSP;
    if (exc_return != basic_return && exc_return != (basic_return & ~FLYOS_EXC_RETURN_BASIC)) {
        return false;
    }
#if !FLYOS_FPU_ENABLE
    if ((exc_return & FLYOS_EXC_RETURN_BASIC) == 0U) {
        return false;
    }
#endif
    size_t bytes = FLYOS_FRAME_EXTENDED_BYTES;
    if ((exc_return & FLYOS_EXC_RETURN_BASIC) != 0U) {
        bytes = FLYOS_FRAME_BASIC_BYTES;
    }
    if ((sp & 7U) != 0U) {
        return false;
    }
    bool range_valid = frame_range_valid(sp, bytes, begin, end);
    if (!range_valid) {
        return false;
    }
    /* 完整帧范围通过后，读取 xPSR 并检查对齐补字。 */
    uint32_t xpsr = ((const uint32_t *)sp)[7];
    if ((xpsr & FLYOS_FRAME_XPSR_THUMB) == 0U || (xpsr & UINT32_C(0x1FF)) != 0U) {
        return false;
    }
    if ((xpsr & FLYOS_XPSR_ALIGNMENT) != 0U) {
        bytes += sizeof(uint32_t);
    }
    return frame_range_valid(sp, bytes, begin, end);
}

/**
 * @brief 校验整数和 FP 软件现场的保存空间。
 *
 * @param[in] sp 硬件帧起点。
 * @param[in] exc_return PSP线程返回编码。
 * @param[in] begin 栈左边界。
 * @param[in] end 栈右边界。
 * @return true 为硬件帧及下方软件保存空间均有效。
 */
static bool frame_save_valid(uintptr_t sp, uint32_t exc_return, uintptr_t begin, uintptr_t end)
{
    bool hardware_valid = frame_hardware_valid(sp, exc_return, begin, end, true);
    if (!hardware_valid) {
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
 * @note 软件帧允许 4 字节对齐；硬件帧须满足 8 字节对齐。
 */
static bool frame_saved_valid(uintptr_t sp, uintptr_t begin, uintptr_t end)
{
    if ((sp & 3U) != 0U) {
        return false;
    }
    bool range_valid = frame_range_valid(sp, FLYOS_FRAME_SOFTWARE_BYTES, begin, end);
    if (!range_valid) {
        return false;
    }
    /* 先保证整数软件帧可读，再信任其中的返回编码来决定是否还需验证高 FP 保存区。 */
    uint32_t exc_return = ((const uint32_t *)sp)[8];
    size_t   bytes      = FLYOS_FRAME_SOFTWARE_BYTES;
    if ((exc_return & FLYOS_EXC_RETURN_BASIC) == 0U) {
        bytes += FLYOS_FRAME_FP_SOFTWARE_BYTES;
    }
    range_valid = frame_range_valid(sp, bytes, begin, end);
    if (!range_valid) {
        return false;
    }
    return frame_hardware_valid(sp + bytes, exc_return, begin, end, true);
}

/*===========================================================================
 * 内部函数：身份与存储范围
 *===========================================================================*/

/**
 * @brief 按 owner 身份查找已绑定域。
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
 * @brief 比较两个半开范围是否相交。
 * @param[in] first 第一个合法半开区间起点。
 * @param[in] last 第一个合法半开区间终点。
 * @param[in] begin 第二个合法半开区间起点。
 * @param[in] end 第二个合法半开区间终点。
 * @return true 为相交；端点相邻不算重叠。
 */
static bool ranges_overlap(uintptr_t first, uintptr_t last, uintptr_t begin, uintptr_t end)
{
    return first < end && begin < last;
}

/**
 * @brief 检查候选是否由单个授权范围完整覆盖。
 * @param[in] ranges 稳定范围表；count 为 0 时允许为空。
 * @param[in] count 表内有效条目数。
 * @param[in] begin 候选半开区间起点。
 * @param[in] end 候选半开区间终点。
 * @return true 为单个表项完整包含候选范围；空或反向范围返回 false。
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
 * @brief 检查候选是否触及项目禁区或可信存储。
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
    if (ranges_overlap(begin, end, (uintptr_t)&protection, (uintptr_t)(&protection + 1)) ||
        ranges_overlap(begin, end, (uintptr_t)domain_pool, (uintptr_t)(domain_pool + FLYOS_MAX_DOMAINS))) {
        return true;
    }
    if (ranges_overlap(begin, end, (uintptr_t)&first_svc_done, (uintptr_t)(&first_svc_done + 1)) ||
        ranges_overlap(begin, end, protection.layout.msp_stack.begin, protection.layout.msp_stack.end)) {
        return true;
    }
    return flyos_port_storage_overlaps(begin, end) || flyos_task_storage_overlaps(begin, end);
}

/**
 * @brief 检查 MPU 区域大小、对齐与地址范围。
 * @param[in] base MPU 候选基址。
 * @param[in] bytes MPU 候选字节数。
 * @return true 为大小、对齐及地址范围可编码。
 */
static bool mpu_geometry_valid(uintptr_t base, size_t bytes)
{
    if (bytes < 32U || (bytes & (bytes - 1U)) != 0U) {
        return false;
    }
    if (bytes > UINT32_MAX || base > UINT32_MAX) {
        return false;
    }
    return (base & (bytes - 1U)) == 0U && bytes <= UINTPTR_MAX - base;
}

/**
 * @brief 检查范围表容量与各项边界。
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

/*===========================================================================
 * 内部函数：MPU 槽读写
 *===========================================================================*/

/**
 * @brief 选择槽并读取基址和属性。
 * @param[in] index 合法槽号；调用者已串行化 MPU 访问。
 * @return 该槽的基址和属性；RNR 保持所选槽号。
 */
static flyos_mpu_region_t mpu_region_read(uint32_t index)
{
    MPU->RNR = index;
    flyos_mpu_region_t region;
    region.base       = MPU->RBAR & UINT32_C(0xFFFFFFE0);
    region.attributes = MPU->RASR;
    return region;
}

/**
 * @brief 先禁用槽，再更新基址和属性。
 * @param[in] index 端口独占且合法的运行槽号。
 * @param[in] region 经保护端口校验的完整槽内容。
 * @note 调用者负责 PRIMASK 窗口及屏障；不关闭整套 MPU。
 */
static void mpu_region_write(uint32_t index, flyos_mpu_region_t region)
{
    MPU->RNR  = index;
    MPU->RASR = 0U;
    MPU->RBAR = region.base;
    MPU->RASR = region.attributes;
}

/*===========================================================================
 * 内部函数：MPU 底图与运行槽
 *===========================================================================*/

/**
 * @brief 判断槽是否由运行窗口或 guard 独占。
 * @param[in] index 正在核对的硬件槽号。
 * @return true 为域窗口或栈 guard 槽。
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
 * @brief 封存或核对静态底图；有效权限由项目保证。
 *
 * @param[in] seal true 封存底图，false 核对已封存底图。
 * @return true 为底图有效；扫描后恢复 RNR。
 * @note 要求 MPU 已启用且 PRIVDEFENA 关闭；首次封存时运行槽须禁用。
 */
static bool mpu_baseline_valid(bool seal)
{
    if (!protection.enabled) {
        return true;
    }
    uint32_t control = MPU->CTRL;
    if ((control & FLYOS_MPU_ENABLE) == 0U || (control & FLYOS_MPU_PRIVDEFENA) != 0U) {
        return false;
    }
    if (((MPU->TYPE >> 8U) & UINT32_C(0xFF)) != protection.layout.expected_regions) {
        return false;
    }
    if (!seal) {
        if (!protection.sealed || control != protection.baseline_control) {
            return false;
        }
    }
    /* RNR 是全局选择寄存器；扫描结束归还选择值，比较时跳过会随任务切换的运行槽。 */
    uint32_t original = MPU->RNR;
    bool     valid    = true;
    for (uint32_t index = 0U; index < FLYOS_PORT_MPU_REGIONS; index++) {
        flyos_mpu_region_t region = mpu_region_read(index);
        if (mpu_runtime_slot(index)) {
            if (seal && (region.attributes & FLYOS_MPU_ENABLE) != 0U) {
                valid = false;
            }
        } else if (seal) {
            protection.baseline[index] = region;
        } else if (region.base != protection.baseline[index].base ||
                   region.attributes != protection.baseline[index].attributes) {
            valid = false;
        }
    }
    MPU->RNR = original;
    if (valid && seal) {
        protection.baseline_control = control;
        protection.sealed           = true;
    }
    return valid;
}

/**
 * @brief 把合法区域大小编码到 RASR.SIZE。
 * @param[in] bytes 已经确认至少 32 字节的 2 次幂大小。
 * @return RASR.SIZE 字段编码。
 */
static uint32_t mpu_size_bits(size_t bytes)
{
    uint32_t exponent = 0U;
    for (size_t remaining = bytes; remaining > 1U; remaining >>= 1U) {
        exponent++;
    }
    return (exponent - 1U) << 1U;
}

/**
 * @brief 安装域窗口与栈 guard，保持 MPU 启用。
 *
 * @param[in] domain 冻结域；NULL 表示恢复父任务并禁用域窗口。
 * @param[in] parent 可信父任务上下文，提供父栈 guard。
 * @note 清除未使用的域槽；最高槽安装无访问权限的 guard，出口恢复原 PRIMASK。
 */
static void mpu_select(const flyos_domain_t *domain, const flyos_context_t *parent)
{
    if (!protection.enabled) {
        return;
    }
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (!mpu_baseline_valid(false)) {
        flyos_port_protection_fault(FLYOS_FAULT_MPU);
    }
    __DSB();
    /* 全预算逐槽改写，未使用项也禁用，防止上一域留下额外可见窗口。 */
    for (uint32_t index = 0U; index < protection.layout.domain_region_count; index++) {
        flyos_mpu_region_t mapping = {0};
        if (domain != NULL && index < domain->region_count) {
            const flyos_region_config_t *region = &domain->regions[index];
            mapping.base                        = (uint32_t)region->base;
            mapping.attributes = FLYOS_MPU_ENABLE | mpu_size_bits(region->size) | FLYOS_MPU_NORMAL_SHAREABLE |
                                 ((uint32_t)region->subregion_disable << 8U) |
                                 (region->access == FLYOS_REGION_READ_WRITE ? FLYOS_MPU_AP_RW : FLYOS_MPU_AP_RO) |
                                 (region->execute ? 0U : FLYOS_MPU_XN);
        }
        mpu_region_write((uint32_t)protection.layout.domain_region_first + index, mapping);
    }
    /* 最高 guard 槽随 PSP 所属栈切换。 */
    uintptr_t guard_base = domain != NULL ? domain->guard_base : parent->guard_base;
    size_t    guard_size = domain != NULL ? domain->guard_size : parent->guard_size;
    if (!mpu_geometry_valid(guard_base, guard_size)) {
        flyos_port_protection_fault(FLYOS_FAULT_MPU);
    }
    flyos_mpu_region_t guard = {.base       = (uint32_t)guard_base,
                                .attributes = FLYOS_MPU_ENABLE | FLYOS_MPU_XN | mpu_size_bits(guard_size)};
    mpu_region_write(protection.layout.stack_guard_region, guard);
    __DSB();
    __ISB();
    __set_PRIMASK(primask);
}

/*===========================================================================
 * 内部函数：域期限与执行入口
 *===========================================================================*/

/**
 * @brief 检查域的绝对截止。
 * @param[in] domain 已接纳且期限冻结的域。
 * @note 等待、执行和抢占共用同一绝对截止，不因重新调度续期。
 */
static void domain_require_deadline(const flyos_domain_t *domain)
{
    if (protection.now_us() >= domain->deadline_us) {
        flyos_port_protection_fault(FLYOS_FAULT_TIMEOUT);
    }
}

/**
 * @brief 核对域帧格式，防止继承可信浮点现场。
 * @param[in] exc_return 已经通过范围检查的异常返回编码。
 */
static void domain_require_frame_format(uint32_t exc_return)
{
    if (exc_return != FLYOS_DOMAIN_EXC_RETURN) {
        flyos_port_fault();
    }
}

/**
 * @brief 在已安装的映射中校验目标帧，并设置线程权限。
 * @param[in] parent 当前可信父任务现场。
 * @param[in] active 正在恢复的活动域，为 NULL 时恢复父任务。
 * @return 校验通过的软件帧起点，供异常出口恢复寄存器。
 */
static uintptr_t context_restore(const flyos_context_t *parent, const flyos_domain_t *active)
{
    uintptr_t begin    = active != NULL ? active->stack_begin : parent->stack_begin;
    uintptr_t end      = active != NULL ? active->stack_end : parent->stack_end;
    uintptr_t saved_sp = active != NULL ? active->saved_sp : parent->saved_sp;
    if (!frame_saved_valid(saved_sp, begin, end)) {
        flyos_port_fault();
    }
    if (active != NULL) {
        domain_require_frame_format(((const uint32_t *)saved_sp)[8]);
    }
    __set_CONTROL(active != NULL ? 3U : 2U);
    __ISB();
    return saved_sp;
}

/**
 * @brief 执行冻结入口，再从固定 SVC 返回。
 * @param[in] entry 由初始 r0 交付的冻结入口。
 */
static void domain_entry(flyos_domain_proc_t entry)
{
    entry();
    flyos_port_domain_return();
}

/*===========================================================================
 * 内部函数：域描述校验与发布
 *===========================================================================*/

/**
 * @brief 检查域窗口的几何、权限与访问范围。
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
    if (region->size < 256U && region->subregion_disable != 0U) {
        return false;
    }
    if (region->subregion_disable == UINT8_MAX || region->base >= FLYOS_DEVICE_START) {
        return false;
    }
    if (region->size > FLYOS_DEVICE_START - region->base) {
        return false;
    }
    /* 小于 256 字节没有子区；更大区域按八等份只核对实际启用块，不因向外取整扩大授权。 */
    size_t chunks      = region->size >= 256U ? 8U : 1U;
    size_t chunk_bytes = region->size / chunks;
    for (size_t index = 0U; index < chunks; index++) {
        if ((region->subregion_disable & (1U << index)) != 0U) {
            continue;
        }
        uintptr_t begin = region->base + index * chunk_bytes;
        uintptr_t end   = begin + chunk_bytes;
        if (!range_in(protection.allowed, protection.layout.allowed_count, begin, end) || range_forbidden(begin, end)) {
            return false;
        }
        if (region->execute && !range_in(protection.executable, protection.layout.executable_count, begin, end)) {
            return false;
        }
        for (size_t other = 0U; other < protection.domain_count; other++) {
            const flyos_domain_t *domain = &domain_pool[other];
            if (ranges_overlap(begin, end, domain->guard_base, domain->stack_end)) {
                return false;
            }
            for (size_t slot = 0U; slot < domain->region_count; slot++) {
                const flyos_region_config_t *existing = &domain->regions[slot];
                if (ranges_overlap(begin, end, existing->base, existing->base + existing->size)) {
                    return false;
                }
            }
        }
    }
    return true;
}

/**
 * @brief 检查域栈是否由完整 RW/XN 窗口覆盖。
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
    if (region->size >= 256U) {
        size_t chunk = region->size / 8U;
        for (size_t index = 0U; index < 8U; index++) {
            uintptr_t low = region->base + index * chunk;
            if ((region->subregion_disable & (1U << index)) != 0U && ranges_overlap(begin, end, low, low + chunk)) {
                return false;
            }
        }
    }
    return true;
}

/**
 * @brief 在临界区内校验并发布域绑定。
 *
 * @param[in] config 调用期间借用的域配置及入口、窗口表。
 * @param[out] out 非空句柄输出，只有全部检查通过后才写入。
 * @return OK 成功；INVALID 配置错误；STATE 为上下文或容量拒绝。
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
    if (config->entry_count > FLYOS_MAX_DOMAIN_ENTRIES || config->regions == NULL) {
        return FLYOS_INVALID;
    }
    if (config->region_count == 0U || config->region_count > protection.layout.domain_region_count) {
        return FLYOS_INVALID;
    }
    if (!flyos_port_stack_valid(config->stack_buffer, config->stack_size, config->guard_buffer, config->guard_size)) {
        return FLYOS_INVALID;
    }
    uintptr_t begin = (uintptr_t)config->stack_buffer;
    uintptr_t end   = begin + config->stack_size;
    uintptr_t guard = (uintptr_t)config->guard_buffer;
    if (range_forbidden(guard, end) || !range_in(protection.allowed, protection.layout.allowed_count, guard, end)) {
        return FLYOS_INVALID;
    }
    /* 入口必须是 Thumb 函数指针；检查去掉标记后的前两个字节位于同一可执行范围。 */
    for (size_t index = 0U; index < config->entry_count; index++) {
        uintptr_t entry   = (uintptr_t)config->entries[index].proc;
        uintptr_t address = entry & ~(uintptr_t)1U;
        if ((entry & 1U) == 0U || address > UINTPTR_MAX - 2U) {
            return FLYOS_INVALID;
        }
        if (!range_in(protection.executable, protection.layout.executable_count, address, address + 2U)) {
            return FLYOS_INVALID;
        }
        for (size_t previous = 0U; previous < index; previous++) {
            if (config->entries[previous].entry_id == config->entries[index].entry_id) {
                return FLYOS_INVALID;
            }
        }
    }
    /* 单个 RW/XN 窗口须完整覆盖栈。 */
    bool stack_mapped = false;
    for (size_t index = 0U; index < config->region_count; index++) {
        const flyos_region_config_t *region = &config->regions[index];
        if (!domain_region_valid(region)) {
            return FLYOS_INVALID;
        }
        if (region_covers_stack(region, begin, end)) {
            stack_mapped = true;
        }
        for (size_t previous = 0U; previous < index; previous++) {
            const flyos_region_config_t *other = &config->regions[previous];
            if (ranges_overlap(region->base, region->base + region->size, other->base, other->base + other->size)) {
                return FLYOS_INVALID;
            }
        }
    }
    if (!stack_mapped) {
        return FLYOS_INVALID;
    }
    /* 复制配置后再发布域，避免抢占时读到未完成状态。 */
    flyos_domain_t *domain = &domain_pool[protection.domain_count];
    domain->owner          = owner;
    domain->stack_begin    = begin;
    domain->stack_end      = end;
    domain->guard_base     = guard;
    domain->guard_size     = config->guard_size;
    domain->entry_count    = config->entry_count;
    domain->region_count   = config->region_count;
    integer_copy(domain->entries, config->entries, config->entry_count * sizeof(*config->entries));
    integer_copy(domain->regions, config->regions, config->region_count * sizeof(*config->regions));
    domain->phase = DOMAIN_IDLE;
    protection.domain_count++;
    *out = domain;
    return FLYOS_OK;
}

/*===========================================================================
 * 端口接口：故障出口
 *===========================================================================*/

/**
 * @brief 关闭 IRQ，调用项目策略后永久停止。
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
 * @brief 报告不可恢复的栈或现场错误。
 */
void flyos_port_fault(void)
{
    flyos_port_protection_fault(FLYOS_FAULT_FRAME);
}

/*===========================================================================
 * 端口接口：栈与保护配置
 *===========================================================================*/

/**
 * @brief 检查永久栈、guard 几何及存储冲突。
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
    if (low == 0U || flyos_task_storage_overlaps(low, end)) {
        return false;
    }
    if (flyos_port_storage_overlaps(low, end) ||
        ranges_overlap(low, end, (uintptr_t)&first_svc_done, (uintptr_t)(&first_svc_done + 1))) {
        return false;
    }
    if (ranges_overlap(low, end, (uintptr_t)&protection, (uintptr_t)(&protection + 1)) ||
        ranges_overlap(low, end, (uintptr_t)domain_pool, (uintptr_t)(domain_pool + FLYOS_MAX_DOMAINS))) {
        return false;
    }
    if (protection.enabled &&
        ranges_overlap(low, end, protection.layout.msp_stack.begin, protection.layout.msp_stack.end)) {
        return false;
    }
    if (guard == NULL && guard_bytes == 0U) {
        return !protection.enabled;
    }
    if (guard == NULL) {
        return false;
    }
    if (!mpu_geometry_valid((uintptr_t)guard, guard_bytes)) {
        return false;
    }
    return guard_bytes <= base && (uintptr_t)guard == base - guard_bytes;
}

/**
 * @brief 冻结保护布局及回调配置。
 *
 * @param[in] config 内核已复制的非空启动描述。
 * @return true 为配置已冻结；失败不发布本次配置。
 */
bool flyos_port_configure(const flyos_kernel_config_t *config)
{
    const flyos_protection_config_t *layout = config->protection;
    if (layout != NULL) {
        uint32_t regions = (MPU->TYPE >> 8U) & UINT32_C(0xFF);
        if (config->now_us == NULL || config->fault == NULL) {
            return false;
        }
        if (layout->ready == NULL || regions != FLYOS_PORT_MPU_REGIONS) {
            return false;
        }
        if (layout->expected_regions != regions || layout->domain_region_count == 0U) {
            return false;
        }
        if (layout->domain_region_count > FLYOS_MAX_DOMAIN_REGIONS || layout->domain_region_first >= regions) {
            return false;
        }
        if (layout->stack_guard_region != regions - 1U ||
            (uint32_t)layout->domain_region_first + layout->domain_region_count > layout->stack_guard_region) {
            return false;
        }
        if (layout->msp_stack.begin >= layout->msp_stack.end || layout->msp_stack.begin % FLYOS_STACK_ALIGNMENT != 0U) {
            return false;
        }
        if (layout->msp_stack.end % FLYOS_STACK_ALIGNMENT != 0U ||
            layout->msp_stack.end - layout->msp_stack.begin < FLYOS_FRAME_MAX_BYTES) {
            return false;
        }
        if (ranges_overlap((uintptr_t)config->idle_guard_buffer,
                           (uintptr_t)config->idle_stack_buffer + config->idle_stack_size,
                           layout->msp_stack.begin,
                           layout->msp_stack.end) ||
            !range_table_valid(layout->executable, layout->executable_count)) {
            return false;
        }
        if (layout->allowed_count != 0U && !range_table_valid(layout->allowed, layout->allowed_count)) {
            return false;
        }
        if (!range_table_valid(layout->forbidden, layout->forbidden_count) || config->idle_guard_buffer == NULL) {
            return false;
        }
        if (config->idle_guard_size == 0U) {
            return false;
        }
        /* 所有拒绝分支在复制前结束；内部表重新指向特权副本，避免启动后借用调用方可变描述。 */
        protection.layout = *layout;
        integer_copy(protection.executable, layout->executable, layout->executable_count * sizeof(*layout->executable));
        if (layout->allowed_count != 0U) {
            integer_copy(protection.allowed, layout->allowed, layout->allowed_count * sizeof(*layout->allowed));
        }
        integer_copy(protection.forbidden, layout->forbidden, layout->forbidden_count * sizeof(*layout->forbidden));
        protection.layout.executable = protection.executable;
        protection.layout.allowed    = protection.allowed;
        protection.layout.forbidden  = protection.forbidden;
        protection.enabled           = true;
    }
    protection.now_us = config->now_us;
    protection.fault  = config->fault;
    return true;
}

/*===========================================================================
 * 端口接口：调度时基与空闲等待
 *===========================================================================*/

/**
 * @brief 初始化异常优先级前停止 SysTick。
 */
void flyos_port_stop_tick(void)
{
    SysTick->CTRL = 0U;
}

/**
 * @brief 校验启动现场、时钟及保护底图，成功后预装 SysTick 重载值。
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
    bool frame_valid = frame_saved_valid(context->saved_sp, context->stack_begin, context->stack_end);
    if (!frame_valid) {
        return false;
    }
    uint32_t clock_hz = flyos_port_get_cpu_clock_hz();
    uint32_t cycles   = clock_hz / FLYOS_TICK_RATE_HZ;
    if (cycles == 0U || clock_hz % FLYOS_TICK_RATE_HZ != 0U) {
        return false;
    }
    if (cycles - 1U > SysTick_LOAD_RELOAD_Msk) {
        return false;
    }
    if (protection.enabled && !protection.layout.ready()) {
        return false;
    }
    if (!mpu_baseline_valid(true)) {
        return false;
    }
    SysTick->LOAD = cycles - 1U;
    return true;
}

/**
 * @brief 屏蔽调度异常、清除挂起并进入首任务汇编入口。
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
void flyos_port_idle(void)
{
    __DSB();
    __WFI();
}

/*===========================================================================
 * 端口接口：初始栈构造
 *===========================================================================*/

/**
 * @brief 构造初始软件帧与硬件帧，保留保护字。
 *
 * @param[in,out] stack_buffer 独占永久栈，8字节对齐。
 * @param[in] stack_size 至少256字节且8的倍数。
 * @param[in] entry 非空任务入口，不得返回。
 * @param[in] param 永久任务上下文，允许为空。
 * @return 初始软件 SP；参数无效时返回 0。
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
    uint32_t  initial_frame[17] = {UINT32_C(0x04040404),
                                   UINT32_C(0x05050505),
                                   UINT32_C(0x06060606),
                                   UINT32_C(0x07070707),
                                   UINT32_C(0x08080808),
                                   UINT32_C(0x09090909),
                                   UINT32_C(0x10101010),
                                   UINT32_C(0x11111111),
                                   FLYOS_EXC_RETURN_PSP,
                                   (uint32_t)(uintptr_t)param,
                                   UINT32_C(0x01010101),
                                   UINT32_C(0x02020202),
                                   UINT32_C(0x03030303),
                                   UINT32_C(0x12121212),
                                   (uint32_t)(uintptr_t)flyos_port_fault,
                                   (uint32_t)((uintptr_t)entry & ~(uintptr_t)1U),
                                   FLYOS_FRAME_XPSR_THUMB};
    uintptr_t top               = (base + stack_size - sizeof(uint32_t)) & ~(uintptr_t)(FLYOS_STACK_ALIGNMENT - 1U);
    uintptr_t saved_sp          = top - sizeof(initial_frame);
    integer_copy((void *)saved_sp, initial_frame, sizeof(initial_frame));
    return saved_sp;
}

/*===========================================================================
 * 端口接口：现场保存与恢复
 *===========================================================================*/

/**
 * @brief 查询 owner 是否处于 ACTIVE，包含被抢占状态。
 * @param[in] owner 已经串行化访问的可信任务身份。
 * @return true 为 owner 的域处于 ACTIVE，包含被抢占状态。
 */
bool flyos_port_domain_active(const flyos_task_t *owner)
{
    const flyos_domain_t *domain = domain_for_owner(owner);
    return domain != NULL && domain->phase == DOMAIN_ACTIVE;
}

/**
 * @brief 校验旧 PSP 的完整保存空间。
 *
 * @param[in] sp 旧PSP硬件帧地址。
 * @param[in] exc_return 硬件建立的异常返回值。
 */
void flyos_port_context_validate(uintptr_t sp, uint32_t exc_return)
{
    flyos_context_t *context = flyos_context_current();
    flyos_domain_t  *domain  = domain_for_owner(flyos_context_owner());
    uintptr_t        begin   = context != NULL ? context->stack_begin : 0U;
    uintptr_t        end     = context != NULL ? context->stack_end : 0U;
    if (domain != NULL && domain->phase != DOMAIN_IDLE) {
        domain_require_deadline(domain);
    }
    if (domain != NULL && domain->phase == DOMAIN_ACTIVE) {
        domain_require_frame_format(exc_return);
        begin = domain->stack_begin;
        end   = domain->stack_end;
    }
    if (context == NULL || !frame_save_valid(sp, exc_return, begin, end)) {
        flyos_port_fault();
    }
}

/**
 * @brief 保存当前身份的 SP，域现场与父现场分开。
 * @param[in] saved_sp 汇编已完成整数及条件 FP 保存的软件 SP。
 */
void flyos_port_context_save(uintptr_t saved_sp)
{
    flyos_context_t *context = flyos_context_current();
    flyos_domain_t  *domain  = domain_for_owner(flyos_context_owner());
    if (context == NULL) {
        flyos_port_fault();
    }
    if (domain != NULL && domain->phase == DOMAIN_ACTIVE) {
        if (!frame_saved_valid(saved_sp, domain->stack_begin, domain->stack_end)) {
            flyos_port_fault();
        }
        domain_require_frame_format(((const uint32_t *)saved_sp)[8]);
        domain->saved_sp = saved_sp;
    } else {
        if (!frame_saved_valid(saved_sp, context->stack_begin, context->stack_end)) {
            flyos_port_fault();
        }
        context->saved_sp = saved_sp;
    }
}

/**
 * @brief 安装可信映射，校验目标帧后交出 SP。
 * @return 完成映射安装与帧校验的软件 SP；失败不返回。
 */
uintptr_t flyos_port_context_select(void)
{
    flyos_context_t *context = flyos_context_current();
    flyos_domain_t  *domain  = domain_for_owner(flyos_context_owner());
    if (context == NULL) {
        flyos_port_fault();
    }
    if (domain != NULL && domain->phase != DOMAIN_IDLE) {
        domain_require_deadline(domain);
    }
    /* 映射仅取可信冻结描述；目标域栈可能只在该运行窗口中可访问。 */
    const flyos_domain_t *active = domain != NULL && domain->phase == DOMAIN_ACTIVE ? domain : NULL;
    mpu_select(active, context);
    return context_restore(context, active);
}

/*===========================================================================
 * 端口接口：固定 SVC 校验与分派
 *===========================================================================*/

/**
 * @brief 校验 SVC 帧、固定来源与域阶段。
 *
 * @param[in] sp 硬件异常帧起点，先确定归属范围再访问。
 * @param[in] exc_return 硬件提供的异常返回编码。
 * @return 已校验的内部动作编号；非法帧、来源或阶段不返回。
 */
uint32_t flyos_port_svc_prepare(uintptr_t sp, uint32_t exc_return)
{
    bool            psp    = (exc_return & 4U) != 0U;
    flyos_domain_t *domain = NULL;
    uintptr_t       begin;
    uintptr_t       end;
    /* 按 EXC_RETURN 和域阶段选择可信栈边界。 */
    if (psp) {
        flyos_context_t *context = flyos_context_current();
        if (!first_svc_done || context == NULL) {
            flyos_port_fault();
        }
        begin  = context->stack_begin;
        end    = context->stack_end;
        domain = domain_for_owner(flyos_context_owner());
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
            flyos_port_fault();
        }
        begin = initial_msp - FLYOS_FRAME_EXTENDED_BYTES - sizeof(uint32_t);
        end   = initial_msp;
    }
    /* PREPARED 的 ENTER 即将保存可信父寄存器，额外校验软件压栈空间；其他动作只需硬件帧。 */
    bool save_parent = false;
    if (psp && domain != NULL) {
        save_parent = domain->phase == DOMAIN_PREPARED;
    }
    bool valid;
    if (save_parent) {
        valid = frame_save_valid(sp, exc_return, begin, end);
    } else {
        valid = frame_hardware_valid(sp, exc_return, begin, end, psp);
    }
    if (!valid) {
        flyos_port_fault();
    }
    if (domain != NULL && domain->phase == DOMAIN_ACTIVE) {
        domain_require_frame_format(exc_return);
    }
    /* PC 的低位和减 2 下界先检查；来源范围确认后才能解引用前一条 Thumb SVC 指令。 */
    uintptr_t pc = ((const uint32_t *)sp)[6];
    if ((pc & 1U) != 0U || pc < 2U) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    if (protection.enabled) {
        if (!range_in(protection.executable, protection.layout.executable_count, pc - 2U, pc)) {
            flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
        }
    } else if (pc != ((uintptr_t)flyos_port_start_resume & ~(uintptr_t)1U)) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    uint16_t instruction = *(const uint16_t *)(pc - 2U);
    /* 同一 SVC 编码出现在别处也不接纳；START 只接受未启动的特权 MSP 固定续址。 */
    if (instruction == FLYOS_SVC_START) {
        if (psp || first_svc_done) {
            flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
        }
        if ((__get_CONTROL() & 1U) != 0U || pc != ((uintptr_t)flyos_port_start_resume & ~(uintptr_t)1U)) {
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
        uint32_t control = __get_CONTROL();
        if ((control & 1U) != 0U || pc != ((uintptr_t)flyos_port_domain_enter_resume & ~(uintptr_t)1U)) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        domain_require_deadline(domain);
        return FLYOS_ACTION_ENTER;
    }
    if (instruction == FLYOS_SVC_RETURN) {
        if (domain->phase != DOMAIN_ACTIVE) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        uint32_t control = __get_CONTROL();
        if ((control & 1U) == 0U || pc != ((uintptr_t)flyos_port_domain_return_resume & ~(uintptr_t)1U)) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        domain_require_deadline(domain);
        return FLYOS_ACTION_RETURN;
    }
    flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
}

/**
 * @brief 分派 START/ENTER/RETURN 并选择目标现场。
 * @param[in] saved_sp ENTER 的已保存父 SP；其他动作不使用。
 * @param[in] action svc_prepare 返回的动作编号。
 * @return 完成权限安装与帧校验的目标软件 SP；失败不返回。
 */
uintptr_t flyos_port_svc_dispatch(uintptr_t saved_sp, uint32_t action)
{
    flyos_context_t *context = flyos_context_current();
    flyos_domain_t  *domain  = domain_for_owner(flyos_context_owner());
    if (context == NULL) {
        flyos_port_fault();
    }
    if (action == FLYOS_ACTION_ENTER) {
        if (domain == NULL || domain->phase != DOMAIN_PREPARED) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        if (!frame_saved_valid(saved_sp, context->stack_begin, context->stack_end)) {
            flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
        }
        domain_require_deadline(domain);
        context->saved_sp = saved_sp;
        domain->parent_sp = saved_sp;
        /* 新域栈不必永久出现在静态底图中，构帧之前先安装其已冻结的合法窗口。 */
        mpu_select(domain, context);
        /* 独立域帧每次从栈顶重建，不沿用上次域寄存器或可信父寄存器内容。 */
        uintptr_t frame_end = domain->stack_end & ~(uintptr_t)7U;
        uintptr_t frame_sp  = frame_end - FLYOS_DOMAIN_SOFTWARE_BYTES - FLYOS_DOMAIN_HARDWARE_BYTES;
        uint32_t *software  = (uint32_t *)frame_sp;
        uint32_t *hardware  = (uint32_t *)(frame_sp + FLYOS_DOMAIN_SOFTWARE_BYTES);
        /* 同时清零整数、S0-S31、FPSCR 和保留字，每次调用均从独立现场开始。 */
        integer_clear(software, FLYOS_DOMAIN_SOFTWARE_BYTES + FLYOS_DOMAIN_HARDWARE_BYTES);
        software[8]      = FLYOS_DOMAIN_EXC_RETURN;
        hardware[0]      = (uint32_t)(uintptr_t)domain->selected_entry;
        hardware[5]      = (uint32_t)(uintptr_t)flyos_port_domain_return;
        hardware[6]      = (uint32_t)((uintptr_t)domain_entry & ~(uintptr_t)1U);
        hardware[7]      = FLYOS_FRAME_XPSR_THUMB;
        domain->saved_sp = frame_sp;
        domain->phase    = DOMAIN_ACTIVE;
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
        context->saved_sp = domain->parent_sp;
        domain->phase     = DOMAIN_RETURNING;
        domain->parent_sp = 0U;
        domain->saved_sp  = 0U;
    } else {
        if (action != FLYOS_ACTION_START || !first_svc_done) {
            flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
        }
        flyos_context_start();
    }
    return flyos_port_context_select();
}

/*===========================================================================
 * 公开接口：域绑定、调用与期限监测
 *===========================================================================*/

/**
 * @brief 串行冻结当前 owner 的域配置。
 * @param[in] config 调用期间稳定的域描述，资源须永久有效。
 * @param[out] out 非空句柄输出，失败保持原值。
 * @return OK 成功；INVALID 配置错误；STATE 为上下文或容量拒绝。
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

/**
 * @brief 按冻结入口执行域调用并检查截止。
 *
 * @param[in] domain 已绑定的不透明句柄，确认身份后才解引用。
 * @param[in] entry_id 冻结表内的入口标识。
 * @param[in] deadline_us 单调微秒时基的绝对截止，不因抢占续期。
 * @return 接纳前过期返回 TIMEOUT；恢复完成且未过期返回 OK。
 */
flyos_status_t flyos_domain_call(flyos_domain_t *domain, uint32_t entry_id, uint64_t deadline_us)
{
    if (!flyos_port_thread_valid(true) || !protection.enabled) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    if (!protection.sealed) {
        flyos_port_protection_fault(FLYOS_FAULT_CONTEXT);
    }
    bool found = false;
    for (size_t index = 0U; index < protection.domain_count; index++) {
        if (domain == &domain_pool[index]) {
            found = true;
        }
    }
    if (!found || domain->owner != flyos_context_owner()) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    if (domain->phase != DOMAIN_IDLE) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    flyos_domain_proc_t entry = NULL;
    for (size_t index = 0U; index < domain->entry_count; index++) {
        if (domain->entries[index].entry_id == entry_id) {
            entry = domain->entries[index].proc;
        }
    }
    if (entry == NULL) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    uint32_t level = flyos_port_enter_critical();
    if (protection.now_us() >= deadline_us) {
        flyos_port_exit_critical(level);
        return FLYOS_TIMEOUT;
    }
    /* 同一串行窗口内冻结入口/期限再发布 PREPARED；离开窗口到 ENTER 的延迟也计入预算。 */
    domain->selected_entry = entry;
    domain->deadline_us    = deadline_us;
    domain->phase          = DOMAIN_PREPARED;
    flyos_port_exit_critical(level);
    flyos_port_domain_enter();
    /* 在同一调度临界区核对可信身份、最终期限并提交完成。 */
    level = flyos_port_enter_critical();
    if (domain->owner != flyos_context_owner() || domain->phase != DOMAIN_RETURNING || (__get_CONTROL() & 3U) != 2U) {
        flyos_port_protection_fault(FLYOS_FAULT_DOMAIN);
    }
    domain_require_deadline(domain);
    domain->phase = DOMAIN_IDLE;
    flyos_port_exit_critical(level);
    return FLYOS_OK;
}

/**
 * @brief 检查全部已接纳且尚未提交完成的域调用，包括可信收尾。
 * @note now >= deadline 即故障；检测延迟受检查周期及中断屏蔽影响。
 */
void flyos_port_domains_check(void)
{
    if (!protection.enabled) {
        return;
    }
    uint64_t now_us = protection.now_us();
    for (size_t index = 0U; index < protection.domain_count; index++) {
        const flyos_domain_t *domain = &domain_pool[index];
        if (domain->phase != DOMAIN_IDLE && now_us >= domain->deadline_us) {
            flyos_port_protection_fault(FLYOS_FAULT_TIMEOUT);
        }
    }
}
