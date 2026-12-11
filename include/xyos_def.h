/**
 * @file xyos_def.h
 * @brief XyOS 裸机微内核 DDK —— 基础类型、状态码、IRP 与驱动对象契约
 *
 * @details
 * ============================================================================
 * 【本文件在整个 SDK 中的定位】
 * ============================================================================
 * 这是 XyWdk（XyOS 第三方驱动开发包）依赖树的**最底层**。它不包含任何其它
 * SDK 头文件，只做三件事：
 *   1. 定义与平台无关的定宽整型（UINT8/16/32/64），供 ABI 布局使用；
 *   2. 定义内核跨模块调用的统一返回码（XYOS_STATUS）与身份凭证（XYOS_HANDLE）；
 *   3. 定义驱动与内核之间**唯一**的二进制契约：`XYOS_IRP` 与
 *      `XYOS_DRIVER_OBJECT`。
 *
 * 【为什么这里的数据类型不用 <stdint.h>】
 *   驱动镜像是在宿主 Windows（Ring-3 构建机）上编译、再被 XyOS 微内核
 *   以裸机方式加载执行的。若引入 `<stdint.h>`，就等于把宿主 CRT 的编译
 *   假设（头文件搜索路径、`__STDC_HOSTED__`、内联实现细节）带进内核态代码。
 *   因此这里直接使用 MSVC/MinGW 都原生支持的 `__int8/__int32/__int64`
 *   关键字，零头文件依赖、零 CRT 依赖。
 *
 * 【为什么 UINT32 / UINT64 必须严格定宽】
 *   内核侧的结构体偏移是由内核自己的编译单元（`xyoskrnl`）固化的。驱动侧
 *   一旦用了 32 位平台上的 `unsigned long`（4 字节）或 64 位平台上的
 *   `unsigned long`（Windows 上是 4 字节、Linux 上是 8 字节），偏移就会
 *   与内核不一致，驱动写回的字段会落到内核眼中的其它字段上 —— 这是最
 *   典型的"能编译、能加载、一通信就蓝屏"的故障模式。
 *
 * @warning 本文件禁止被第三方驱动单独 `#include`。请统一包含 `xyddk.h`，
 *          由它按拓扑顺序装载整条依赖链。
 *
 * @version 2.0.0
 * @copyright Copyright (c) XyOS Core Team. All rights reserved.
 */

#pragma once

// =============================================================================
// [板块 1] 基础数据类型与系统级凭证
// =============================================================================

/**
 * @defgroup xyos_base_types 基础数据类型
 * @brief 消除平台与编译器差异的定宽整型，保证跨模块结构体布局绝对一致
 *
 * @details
 * XyOS 的驱动 ABI 是"编译期固化、运行期不可协商"的：内核按自己的
 * `sizeof/offsetof` 读写结构体字段，驱动也按自己的。二者只有在
 * **类型宽度完全一致**时才可能达成一致。因此这里只允许出现显式位宽类型。
 *
 * @{
 */

/**
 * @note 这里为什么不用 `unsigned __int8` 一刀切
 *       `__int8` / `__int16` / `__int32` 是 **MSVC 私有扩展**，GCC / Clang
 *       一个都不认，会直接甩 `'UINT32' does not name a type`。
 *       而本仓库明确要支持 MinGW 与跨平台 CMake 构建，所以必须分两套。
 *
 *       MSVC 分支保留 `__intN` 而非 `unsigned char/short/int`：
 *       它们在 MSVC 上语义完全等价，但 `__int64` 与 `long long` 在
 *       `/W4` 下的告警表现不同，保留原样可让几十年积累的 MSVC 经验
 *       与调试器显示保持一致。
 *
 *       两条分支的**位宽与对齐**必须逐字节一致 —— 下面的
 *       `static_assert` 就是为此存在的。
 */
#if defined(_MSC_VER)
typedef unsigned __int8  UINT8;   ///< 8  位无符号整型 (1 字节) —— 仅用于布尔/枚举/字节流
typedef unsigned __int16 UINT16;  ///< 16 位无符号整型 (2 字节) —— PCIe 的 Bus/Dev/Func 等
typedef unsigned __int32 UINT32;  ///< 32 位无符号整型 (4 字节) —— 长度、索引、向量号
typedef unsigned __int64 UINT64;  ///< 64 位无符号整型 (8 字节) —— 句柄、地址、容量、TSC
typedef signed __int8    INT8;    ///< 8  位有符号整型 (1 字节)
typedef signed __int16   INT16;   ///< 16 位有符号整型 (2 字节)
typedef signed __int32   INT32;   ///< 32 位有符号整型 (4 字节)
typedef signed __int64   INT64;   ///< 64 位有符号整型 (8 字节) —— 文件游标相对偏移 Seek 等
#else
typedef unsigned char      UINT8;   ///< 8  位无符号整型 (1 字节)，GCC / Clang 分支
typedef unsigned short     UINT16;  ///< 16 位无符号整型 (2 字节)，GCC / Clang 分支
typedef unsigned int       UINT32;  ///< 32 位无符号整型 (4 字节)，GCC / Clang 分支
typedef unsigned long long UINT64;  ///< 64 位无符号整型 (8 字节)，GCC / Clang 分支
typedef signed char        INT8;    ///< 8  位有符号整型 (1 字节)
typedef signed short       INT16;   ///< 16 位有符号整型 (2 字节)
typedef signed int         INT32;   ///< 32 位有符号整型 (4 字节)
typedef signed long long   INT64;   ///< 64 位有符号整型 (8 字节)
#endif
typedef char CHAR8;                 ///< 8 位标准 ASCII/UTF-8 字符

/* 位宽护栏：任何一条不成立，整个 ABI 就已经崩了，必须在编译期拦住。 */
static_assert(sizeof(UINT8)  == 1, "UINT8 必须是 1 字节");
static_assert(sizeof(UINT16) == 2, "UINT16 必须是 2 字节");
static_assert(sizeof(UINT32) == 4, "UINT32 必须是 4 字节");
static_assert(sizeof(UINT64) == 8, "UINT64 必须是 8 字节");

/**
 * @brief 操作系统模块安全凭证（Capability Handle）
 *
 * @details
 * 一个由微内核户籍库（`LdrMgr` / `DevMgr`）签发、受内核严格保护的 64 位令牌。
 * 内核用它回答两个问题：
 *   - "你是谁"（这个调用来自哪个已注册模块）；
 *   - "你能做什么"（该模块是否被授权访问目标资源）。
 *
 * **为什么设计成不可伪造的句柄而不是权限位图**
 *   位图式的权限标记（如 `CanWriteMemory`）一旦被驱动读到就能被写回，
 *   而句柄只是一个不透明数字：驱动即便把 `g_XyMyHandle` 的值改成别的数字，
 *   也只会得到一个"无效身份"的拒绝，而不会凭空获得更高权限。所有真正的
 *   权限判定都发生在内核侧，句柄只是索引。
 *
 * @note 第三方开发者**永远不需要**手动管理此句柄。`XyWdk.lib` 里的垫片
 *       `GsXyDriverEntry()` 会在驱动被加载的瞬间自动截获内核下发的凭证，
 *       随后由 41 个 `Xy*` 包装函数在每次调用时隐式注入首参。
 */
typedef UINT64 XYOS_HANDLE;
typedef UINT64 XYOS_FILE_HANDLE;        ///< 主内核 xyoskrnl 签发的受控文件句柄 (绑定访问权限与共享锁)
#define XYOS_INVALID_HANDLE      0ULL   ///< 无效模块句柄
#define XYOS_INVALID_FILE_HANDLE 0ULL   ///< 无效受控文件句柄

/**
 * @brief 驱动业务执行状态码
 *
 * @details
 * 全系统 API 的统一返回值类型。之所以用 64 位而不是 32 位：
 * 裸机下 `RAX` 寄存器天然是 64 位宽的，返回 32 位会引入一条额外的
 * 零扩展/符号扩展指令；而在高频 IOCTL 路径上，这类指令的累积开销可观。
 *
 * @note 成功只有一个值（`XYOS_SUCCESS` = 0），失败只区分
 *       "成功" 与 "失败"（`XYOS_UNSUCCESSFUL` = 全 1）。这是刻意为之：
 *       裸机驱动的错误处理路径必须极短，细粒度错误码应通过
 *       `XyDbgPrint()` 输出到内核日志，而不是塞进返回值。
 */
typedef UINT64 XYOS_STATUS;

/** @} */

// =============================================================================
// [板块 2] 状态码与系统级常量
// =============================================================================

/**
 * @defgroup xyos_status_codes 状态码与服务等级常量
 * @brief 系统调用的标准返回值与线程优先级阶梯
 * @{
 */

/** @brief 操作成功，内核系统运转正常 */
#define XYOS_SUCCESS              0

/**
 * @brief 操作失败（通用、不细分原因）
 * @details 之所以取 `0xFFFFFFFFFFFFFFFF` 而不是 -1：让 `XYOS_STATUS` 保持
 *          无符号语义，避免调用方在 `if (status < 0)` 与 `if (status != 0)`
 *          之间产生歧义。同时全 1 的位模式在调试器里极易辨识。
 */
#define XYOS_UNSUCCESSFUL         0xFFFFFFFFFFFFFFFFULL

/**
 * @defgroup xyos_thread_priority 线程调度优先级
 * @brief 传给 `XyCreateThread()` 的第三参数，决定线程在就绪队列中的地位
 *
 * @note 数值越大优先级越高。之所以从 1 开始而不是 0：0 被保留用作
 *       "创建失败/未指定"的哨兵值，便于调用方用 `if (tid == 0)` 判断失败。
 * @{
 */
#define XYOS_THREAD_PRIORITY_LOW    1  ///< 低优先级：后台轮询、垃圾回收等可延迟任务
#define XYOS_THREAD_PRIORITY_NORMAL 2  ///< 普通优先级：绝大多数驱动业务逻辑的默认档位
#define XYOS_THREAD_PRIORITY_HIGH   3  ///< 高优先级：对延迟极敏感的中断下半部(DPC)类工作

// 内核分级调试日志等级常量 (供 XyDbgPrintEx 使用)
#define XYOS_LOG_LEVEL_INFO         0U ///< 常规信息日志 [INFO ]
#define XYOS_LOG_LEVEL_WARN         1U ///< 警告信息日志 [WARN ]
#define XYOS_LOG_LEVEL_ERROR        2U ///< 错误信息日志 [ERROR]

/**
 * @brief 内核轻量级定时器回调函数原型 (供 XyRegisterTimer 使用)
 * @param[in] TimerId 触发本次回调的内核定时器 ID
 * @param[in] Context 注册定时器时传入的驱动自定义上下文指针
 */
typedef void (*XYOS_TIMER_CALLBACK)(UINT32 TimerId, void* Context);
/** @} */

/** @} */

// =============================================================================
// [板块 3] I/O 请求路由体系 (IRP) 与驱动对象
// =============================================================================

/**
 * @defgroup xyos_irp_mj IRP 主功能码
 * @brief `XYOS_IRP::MajorFunction` 与 `XYOS_DRIVER_OBJECT::MajorFunction[]` 的索引
 *
 * @details
 * 语义刻意对标 Windows WDK 的 `IRP_MJ_*`，让已有驱动开发者零学习成本；
 * 但**数值不保证与 Windows 相同**，因此绝不可跨系统复用常量。
 *
 * 本 SDK 开放了 0-9 共 10 个通道，比内核当前实际使用的 6 个更多。
 * 这样做是因为 `MajorFunction[]` 的长度由 `XYOS_IRP_MJ_MAXIMUM`(32) 锁死，
 * 多开放几个具名常量不占任何内存，却能让驱动提前用上未来才会启用的通道，
 * 而不必等 SDK 升级。
 *
 * @warning 数组索引直接使用这些数值，因此 `MajorFunction[]` 的长度
 *          **必须**等于 `XYOS_IRP_MJ_MAXIMUM`，且任何已发布常量的数值
 *          永久冻结 —— 改动会让老驱动的函数指针落到错误的索引上。
 * @{
 */

#define XYOS_IRP_MJ_CREATE                   0  ///< 打开/创建设备对象（Host 侧 `XyOpenDevice`）
#define XYOS_IRP_MJ_CLOSE                    1  ///< 关闭设备对象，引用计数减一
#define XYOS_IRP_MJ_READ                     2  ///< 从设备读取数据
#define XYOS_IRP_MJ_WRITE                    3  ///< 向设备写入数据
#define XYOS_IRP_MJ_DEVICE_CONTROL           4  ///< 设备控制（Host 侧 IOCTL 的唯一入口）
#define XYOS_IRP_MJ_INTERNAL_DEVICE_CONTROL  5  ///< 内核私有高速控制（仅供 Ring-0 模块之间互调）
#define XYOS_IRP_MJ_CLEANUP                  6  ///< 句柄被意外终止/强杀时的残余清理
#define XYOS_IRP_MJ_FLUSH_BUFFERS            7  ///< 强制缓存刷盘（块设备驱动必备）
#define XYOS_IRP_MJ_POWER                    8  ///< [预留] 电源状态切换（休眠/唤醒）
#define XYOS_IRP_MJ_PNP                      9  ///< [预留] 即插即用（设备热拔插）
#define XYOS_IRP_MJ_MAXIMUM                  32 ///< 【架构锁死】分发通道上限，`MajorFunction[]` 长度必须等于它

/** @} */

/**
 * @struct XYOS_IRP
 * @brief 微内核标准 I/O 请求包（I/O Request Packet）
 *
 * @details
 * 规范全系统所有驱动 `MajorFunction` 的标准通讯载体。内核在分发一次
 * IOCTL 时会构造（或复用）一个 `XYOS_IRP`，把调用方提供的输入/输出
 * 缓冲区指针填进去，然后把它的指针交给驱动。
 *
 * 【为什么 `Status` 与 `Information` 直接内嵌，而不像 WDK 那样放在二级子结构】
 *   裸机环境下每一次跨模块调用都要手动解引用总线函数指针。结构体层级
 *   越深，生成的机器码越多、cache 行占用越散。扁平化之后
 *   `Irp->Status = XYOS_SUCCESS;` 就是一条 store 指令，在高频 IOCTL
 *   路径上收益直接可见。代价是与 Windows WDK 不二进制兼容 —— 但 XyOS
 *   本来就是全新 ABI，不存在兼容包袱。
 *
 * 【为什么这里【没有】`#pragma pack(1)` —— 一次真实的 ABI 事故复盘】
 *   本头文件的历史版本曾用 `#pragma pack(push,1)` 包裹本结构体，得到
 *   `sizeof(XYOS_IRP) == 84`。而内核侧（`xyoskrnl` 使用的
 *   `xyos_bus.h`）对同一结构体**没有任何 pack 指令**，走编译器自然对齐，
 *   得到 `sizeof(XYOS_IRP) == 88`。两者的字段偏移差异如下：
 *
 *   | 字段              | pack(1) 偏移 | 自然对齐偏移 |
 *   |-------------------|--------------|--------------|
 *   | OutputBuffer      | 20           | 24           |
 *   | Status            | 36           | 40           |
 *   | UserContext       | 44           | 48           |
 *   | Reserved          | 52           | 56           |
 *
 *   于是驱动按偏移 36 写 `Status`，内核却按偏移 40 去读 —— 内核读到的是
 *   恒为 0 的填充字节，于是**每一次 IOCTL 都被判为失败**；更糟的是驱动
 *   写入的 8 字节 `Status` 覆盖了内核眼中 `Information`(32..35) 与填充区
 *   (36..39)，把"回写字节数"污染成垃圾值。这种缺陷不会崩溃，只会让
 *   所有通信静默失灵，极难定位。
 *
 *   结论：**本结构体的布局必须以内核侧为准 = 自然对齐**。因此这里
 *   既不 pack，也绝不允许任何一方单独 pack。为防止回归，文件末尾追加了
 *   `static_assert(sizeof(XYOS_IRP) == 88)` 等编译期锁。
 *
 * @warning 驱动**必须**在处理函数返回前填好 `Irp->Status`。忘记填写会让
 *          调用方读到上一个请求残留的状态，产生极难复现的随机失败。
 */
struct XYOS_IRP {
    UINT32      MajorFunction;          ///< 当前 IRP 主功能码（取 `XYOS_IRP_MJ_*`）
    UINT32      IoControlCode;          ///< 控制码，仅 `XYOS_IRP_MJ_DEVICE_CONTROL` 有效
    void*       InputBuffer;            ///< 输入缓冲区首地址（调用方提供，驱动只读）
    UINT32      InputBufferLength;      ///< 输入缓冲区的有效字节数
    void*       OutputBuffer;           ///< 输出缓冲区首地址（调用方提供，驱动写入）
    UINT32      OutputBufferLength;     ///< 输出缓冲区容量上限，驱动写入时不得越界
    UINT32      Information;            ///< 驱动实际回写/处理成功的字节数（对标 IoStatus.Information）
    XYOS_STATUS Status;                 ///< 驱动处理结果状态码（对标 IoStatus.Status），返回前必须填写
    void*       UserContext;            ///< 调用方上下文指针，内核原样透传，驱动可自由使用
    UINT64      Reserved[4];            ///< ABI 扩展预留池（32 字节，保证未来加字段不挪动既有偏移）
};

/**
 * @brief 标准 I/O 请求分发函数签名
 *
 * @param[in]     DeviceHandle 接收请求的目标设备/驱动对象的合法身份凭证
 * @param[in,out] Irp          待处理的 I/O 请求包（驱动需在返回前写回 `Status`）
 * @return 驱动实际处理结果状态码（同时也必须写回 `Irp->Status`）
 *
 * @note 该函数由驱动在 `XYOS_DRIVER_OBJECT::MajorFunction[]` 中注册，内核在
 *       调用前会用 SEH 保护伞包裹，即使驱动崩溃也不会直接拖垮调用方。
 */
typedef XYOS_STATUS(*XYOS_DISPATCH_ROUTINE)(XYOS_HANDLE DeviceHandle, XYOS_IRP* Irp);

/**
 * @struct XYOS_DRIVER_OBJECT
 * @brief XyOS 标准微内核驱动对象（内核户籍库中的"身份证 + 服务目录"）
 *
 * @details
 * 驱动被加载后，内核会**自己分配**这个结构体、填好其中所有 `[系统只读]`
 * 字段，然后把指针作为唯一参数传给驱动的 `GsXyDriverEntry()`。
 * 驱动在这个结构体里写上自己的分发函数表与卸载回调，再交回给内核注册；
 * 此后任何模块只要持有这个指针，就能通过总线直接发包，全程零字符串开销。
 *
 * @warning 字段顺序一旦发布即冻结。新增能力请放进 `Reserved[32]`，
 *          否则老驱动按旧偏移读取时会读到垃圾指针并蓝屏。
 */
struct XYOS_DRIVER_OBJECT {
    /**
     * @brief 结构体自身体积（版本代差的交叉校验器）
     * @details 内核在分配时填入 `sizeof(XYOS_DRIVER_OBJECT)`。
     *          `GsXyDriverEntry()` 会用 `StructSize < sizeof(XYOS_DRIVER_OBJECT)`
     *          做一次判断：若内核认为的大小比驱动编译期预期更小，说明
     *          **旧内核正在加载新驱动**，此时驱动一旦访问新增的 `Reserved`
     *          槽位就会越界。判据刻意用 `<` 而不是 `!=`：
     *          新内核加载老驱动是安全的（老驱动只会访问自己声明过的那部分），
     *          只有反方向才必须拒绝。
     */
    UINT64      StructSize;

    UINT64      KernelVersion;       ///< [系统只读] 宿主 XyOS 微内核版本号（0x00020000 = v2.0.0）
#define XYOS_KERNEL_VERSION_CURRENT 0x00020300ULL ///< XyOS v2.3.0 内核主干 ABI 版本号
    UINT64      DriverBase;          ///< [系统只读] 驱动 PE 镜像在物理内存中的展开基址
    UINT64      DriverSize;          ///< [系统只读] 驱动 PE 镜像占据的物理内存总字节数
    XYOS_HANDLE DriverHandle;        ///< [系统只读] 驱动合法身份凭证，由内核户籍库发放
    char        DriverName[64];      ///< [系统只读] 驱动模块明文名称，超长截断并补 '\0'

    /**
     * @brief 驱动专属全局上下文（Driver Extension）
     * @details 供开发者自由挂载自定义全局结构体（内存账本、自旋锁、线程状态等）。
     *          内核**绝不触碰**此字段，它完全属于驱动自己。
     *          典型用法：在 `XyDriverEntry` 里分配一个设备上下文挂上去，
     *          在各个 `MajorFunction` 里再取出来，避免全局变量污染。
     */
    void* DriverExtension;

    /**
     * @brief I/O 请求路由分发总表
     * @details 按 `XYOS_IRP_MJ_*` 索引注册各通道的处理入口。
     *          未实现的槽位**必须**保持 `nullptr` —— 内核在分发前会判空并
     *          返回 `XYOS_UNSUCCESSFUL`，不会盲目调用野指针。
     */
    XYOS_DISPATCH_ROUTINE MajorFunction[XYOS_IRP_MJ_MAXIMUM];

    /**
     * @brief 驱动卸载清理回调
     * @warning 必须在 `XyDriverEntry` 成功退出前赋值。若为 `nullptr`，
     *          加载器会在入口返回后**直接拒绝该驱动**（无法安全卸载的驱动
     *          不允许常驻内核），`XyUnloadDriver` 也无从释放其持有的
     *          DMA 缓冲区、定时器、符号链接等资源。
     */
    void (*DriverUnload)(struct XYOS_DRIVER_OBJECT* DriverObject);

    /**
     * @brief 终极 ABI 预留扩展池
     * @details 占位 256 字节（32 个 64 位槽位）。确保未来 XyOS 增加新能力时，
     *          即使往本结构体追加字段，也不会导致旧驱动的字段偏移整体错位。
     */
    UINT64      Reserved[32];
};

/**
 * @def XYOS_INIT
 * @brief 强制规定的驱动业务入口点签名宏
 *
 * @details
 * 第三方开发者必须用此宏声明入口，例如：
 * @code
 * XYOS_INIT XyDriverEntry(XYOS_DRIVER_OBJECT* DriverObject) { ... }
 * @endcode
 *
 * 【三个修饰符各自为什么必须存在】
 *   - `extern "C"`：内核按**未修饰的原始符号名** `XyDriverEntry` 做符号解析，
 *     若被 C++ 名字修饰（name mangling）变成 `?XyDriverEntry@@YA...`，
 *     链接期就会"找不到符号"。
 *   - `__declspec(dllexport)`：驱动是一个 PE DLL，入口必须出现在导出表里，
 *     否则加载器无法通过 `GetProcAddress` 语义找到它。
 *   - `__cdecl`：x64 只有一种调用约定，此修饰在 x64 上无副作用；保留它是
 *     为了让 32 位交叉编译时行为可预期，并作为文档性的显式声明。
 */
#define XYOS_INIT extern "C" __declspec(dllexport) XYOS_STATUS __cdecl


// =============================================================================
// [板块 3.5] 受控文件子系统常量、目录项、句柄状态与 xHCI 设备查询契约
// =============================================================================

/**
 * @defgroup xyos_file_constants 受控文件子系统权限、共享模式与处置策略常量
 * @{
 */
// 1. 句柄请求访问权限掩码 (DesiredAccess)
#define XYOS_FILE_ACCESS_READ           0x00000001U ///< 只读访问权限 (允许 Read / Seek / GetSize)
#define XYOS_FILE_ACCESS_WRITE          0x00000002U ///< 写入访问权限 (允许随机偏移或覆盖 Write / Truncate / Flush)
#define XYOS_FILE_ACCESS_APPEND         0x00000004U ///< 尾部追加权限 (每次写入自动追加至文件末尾 EOF)
#define XYOS_FILE_ACCESS_DELETE         0x00000008U ///< 删除权限
#define XYOS_FILE_ACCESS_READWRITE      (XYOS_FILE_ACCESS_READ | XYOS_FILE_ACCESS_WRITE)
#define XYOS_FILE_ACCESS_ALL            (XYOS_FILE_ACCESS_READ | XYOS_FILE_ACCESS_WRITE | XYOS_FILE_ACCESS_APPEND | XYOS_FILE_ACCESS_DELETE)

// 2. 文件并发共享模式掩码 (ShareMode)
#define XYOS_FILE_SHARE_NONE            0x00000000U ///< 独占模式 (读写独占，拒绝任何其他句柄同时打开该文件)
#define XYOS_FILE_SHARE_READ            0x00000001U ///< 共享读模式 (允许其他调用方以只读方式并发打开)
#define XYOS_FILE_SHARE_WRITE           0x00000002U ///< 共享写模式 (允许其他调用方以写入/追加方式并发打开)
#define XYOS_FILE_SHARE_DELETE          0x00000004U ///< 共享删除模式 (允许在句柄存活期删除文件)
#define XYOS_FILE_SHARE_READWRITE       (XYOS_FILE_SHARE_READ | XYOS_FILE_SHARE_WRITE)
#define XYOS_FILE_SHARE_ALL             (XYOS_FILE_SHARE_READ | XYOS_FILE_SHARE_WRITE | XYOS_FILE_SHARE_DELETE)

// 3. 文件打开/创建处置策略 (CreationDisposition)
#define XYOS_FILE_CREATE_NEW            1U ///< 仅创建新文件；若目标文件已存在则失败返回 XYOS_INVALID_FILE_HANDLE
#define XYOS_FILE_CREATE_ALWAYS         2U ///< 总是创建文件；若已存在则截断清空为 0 字节 (需 WRITE 权限)
#define XYOS_FILE_OPEN_EXISTING         3U ///< 仅打开现有文件；若目标文件不存在则失败返回 XYOS_INVALID_FILE_HANDLE
#define XYOS_FILE_OPEN_ALWAYS           4U ///< 打开现有文件；若不存在则自动创建新空文件
#define XYOS_FILE_TRUNCATE_EXISTING     5U ///< 打开现有文件并立即截断清空为 0 字节；若不存在则失败 (需 WRITE 权限)

// 4. 文件句柄读写游标定位基准 (SeekOrigin)
#define XYOS_FILE_SEEK_SET              0U ///< 从文件开头算起 (Offset)
#define XYOS_FILE_SEEK_CUR              1U ///< 从当前句柄游标位置算起 (CurrentOffset + Offset)
#define XYOS_FILE_SEEK_END              2U ///< 从文件末尾算起 (FileSize + Offset)
/** @} */

#pragma pack(push, 1)

struct XYOS_XHCI_CONTROLLER_INFO {
    UINT8  IsInitialized;
    UINT8  IsHardwareRunning;
    UINT16 Bus;
    UINT16 Device;
    UINT16 Function;
    UINT16 VendorId;
    UINT16 DeviceId;
    UINT64 MmioBase;
    UINT64 EcamBase;
    UINT16 HciVersion;
    UINT8  MaxSlots;
    UINT8  MaxPorts;
    UINT32 ContextSize;
    UINT32 InterruptVector;
    UINT32 EnumeratedDeviceCount;
    UINT8  ActiveStorageSlotId;
    UINT8  ActiveStoragePort;
};

#define XYOS_USB_BULK_USE_MSG_EP  0x80000000U

struct XYOS_USB_DEVICE_INFO {
    UINT8  SlotId;
    UINT8  RootHubPort;
    UINT8  PortSpeed;
    UINT8  DeviceClass;
    UINT8  DeviceSubClass;
    UINT8  DeviceProtocol;
    UINT8  InterfaceClass;
    UINT8  InterfaceSubClass;
    UINT8  InterfaceProtocol;
    UINT8  IsMassStorage;
    UINT8  IsStorageReady;
    UINT8  ConfigurationValue;
    UINT16 UsbSpecBcd;
    UINT16 VendorId;
    UINT16 ProductId;
    UINT16 DeviceBcd;
    UINT8  BulkInEpAddr;
    UINT8  BulkOutEpAddr;
    UINT16 BulkInMaxPacket;
    UINT16 BulkOutMaxPacket;
    UINT8  InterfaceNumber;
    UINT8  BulkInMsgEpAddr;
    UINT8  BulkOutMsgEpAddr;
    UINT8  AicChipStage;
    UINT16 BulkMsgMaxPacket;
    UINT16 ReservedPad;
    UINT32 BlockSize;
    UINT64 TotalBlocks;
    CHAR8  ManufacturerStr[32];
    CHAR8  ProductStr[32];
    CHAR8  SerialNumberStr[32];
};

struct XYOS_XHCI_STORAGE_INFO {
    UINT8  IsReady;
    UINT8  RootHubPort;
    UINT8  SlotId;
    UINT8  PortSpeed;
    UINT16 ControllerBus;
    UINT16 ControllerDev;
    UINT16 ControllerFunc;
    UINT16 VendorId;
    UINT16 ProductId;
    UINT32 BlockSize;
    UINT64 TotalBlocks;
    CHAR8  VendorString[16];
    CHAR8  ProductString[24];
    CHAR8  SerialString[32];
};

struct XYOS_FS_VOLUME_INFO {
    UINT8  IsMounted;
    UINT8  BackendMode;
    UINT8  PartitionType;
    UINT8  SectorsPerCluster;
    UINT32 BytesPerSector;
    UINT32 BytesPerCluster;
    UINT64 PartitionStartLba;
    UINT64 PartitionSectors;
    UINT64 TotalCapacityBytes;
    UINT32 FatStartLba;
    UINT32 FatSizeSectors;
    UINT32 DataStartLba;
    UINT32 RootDirCluster;
    CHAR8  VolumeLabel[16];
    CHAR8  FileSystemType[12];
};

struct XYOS_FS_DIR_ENTRY {
    CHAR8  FileName[64];
    UINT64 FileSize;
    UINT32 FirstCluster;
    UINT8  Attributes;
    UINT8  IsDirectory;
    UINT8  Reserved[2];
};

struct XYOS_FILE_HANDLE_INFO {
    XYOS_FILE_HANDLE FileHandle;
    XYOS_HANDLE      OwnerModule;
    UINT32           GrantedAccess;
    UINT32           ShareMode;
    UINT64           CurrentOffset;
    UINT64           FileSize;
    UINT32           OpenRefCount;
    UINT8            IsExclusive;
    UINT8            Reserved[3];
    CHAR8            FilePath[260];
};


// =========================================================================
// [新增] XyOS 内核网络协议栈 (IPv4/IPv6 + TCP/UDP + ICMP/ARP + Wi-Fi 6 动态扫描与持久化) 与受控 Socket 契约
// =========================================================================

typedef UINT64 XYOS_SOCKET_HANDLE;
#define XYOS_INVALID_SOCKET_HANDLE          ((XYOS_SOCKET_HANDLE)0ULL)

// 地址族 (Address Family / Domain)
#define XYOS_AF_UNSPEC                      0U
#define XYOS_AF_INET                        2U      ///< IPv4 协议族
#define XYOS_AF_INET6                       23U     ///< IPv6 协议族

// 套接字类型 (Socket Type)
#define XYOS_SOCK_STREAM                    1U      ///< TCP 面向连接可靠字节流
#define XYOS_SOCK_DGRAM                     2U      ///< UDP 无连接数据报
#define XYOS_SOCK_RAW                       3U      ///< ICMP / 原始 IP 报文

// 传输层协议号 (IP Protocol)
#define XYOS_IPPROTO_IP                     0U
#define XYOS_IPPROTO_ICMP                   1U      ///< ICMPv4 (Ping)
#define XYOS_IPPROTO_TCP                    6U      ///< TCP 传输控制协议
#define XYOS_IPPROTO_UDP                    17U     ///< UDP 用户数据报协议
#define XYOS_IPPROTO_IPV6                   41U     ///< IPv6 封装
#define XYOS_IPPROTO_ICMPV6                 58U     ///< ICMPv6 (Ping6 / NDP)

// Socket 收发标志位 (Flags)
#define XYOS_MSG_NONE                       0x0000U
#define XYOS_MSG_PEEK                       0x0002U ///< 窥视接收缓冲区而不消费数据
#define XYOS_MSG_DONTWAIT                   0x0040U ///< 非阻塞立即返回

// Wi-Fi 无线频段常量 (2.4G / 5G / 6G)
#define XYOS_WIFI_BAND_UNKNOWN              0U
#define XYOS_WIFI_BAND_2_4GHZ               1U      ///< 2.4 GHz 频段 (信道 1 ~ 14, 穿墙强)
#define XYOS_WIFI_BAND_5GHZ                 2U      ///< 5 GHz 频段 (信道 36 ~ 165, 高带宽低干扰)
#define XYOS_WIFI_BAND_6GHZ                 3U      ///< 6 GHz 频段 (Wi-Fi 6E)

// Wi-Fi 无线加密认证类型
#define XYOS_WIFI_SEC_OPEN                  0U      ///< 开放无密码网络
#define XYOS_WIFI_SEC_WPA_PSK               1U      ///< WPA-PSK
#define XYOS_WIFI_SEC_WPA2_PSK              2U      ///< WPA2-PSK (AES-CCMP)
#define XYOS_WIFI_SEC_WPA3_SAE              3U      ///< WPA3-SAE
#define XYOS_WIFI_SEC_WPA2_WPA3             4U      ///< WPA2/WPA3 混合个人级加密

// 网络连通性状态位掩码 (供 XyNetGetConnectivityState 判断当前处于未连接、局域网还是公网互联网)
#define XYOS_NET_CONN_DISCONNECTED          0x00000000U ///< 尚未连接任何网络
#define XYOS_NET_CONN_ADAPTER_UP            0x00000001U ///< AIC8800D80 (0xA69C:0x8D81 MI_02) 硬件通道已激活
#define XYOS_NET_CONN_WIFI_ASSOC            0x00000002U ///< 已完成 Wi-Fi 无线热点关联与四次握手
#define XYOS_NET_CONN_LAN_IPV4              0x00000004U ///< 已获取路由器分配的局域网 IPv4 地址 (局域网已通)
#define XYOS_NET_CONN_LAN_IPV6              0x00000008U ///< 已生成局域网 IPv6 Link-Local 地址 (fe80::/64)
#define XYOS_NET_CONN_WAN_IPV4              0x00000010U ///< 已连通公网 IPv4 互联网 (可访问外网 IPv4)
#define XYOS_NET_CONN_WAN_IPV6              0x00000020U ///< 已获取公网全局 IPv6 地址并连通 IPv6 互联网

// Socket 异步事件回调类型 (供 XySocketRegisterCallback 事件驱动通知使用)
#define XYOS_SOCK_EVT_ACCEPT                1U      ///< 监听端口收到新连接 (回调直接传入新签发的 AcceptedClientSocket)
#define XYOS_SOCK_EVT_CONNECTED             2U      ///< 客户端连接远端服务器成功
#define XYOS_SOCK_EVT_RX_DATA               3U      ///< 收到 TCP 数据流或 UDP 数据报 (回调直接传入 DataBuffer 与 DataLength)
#define XYOS_SOCK_EVT_CLOSED                4U      ///< 连接被远端关闭 (FIN / RST)

// 常用 IPv4 地址构造宏 (主机字节序: 例如 XYOS_IPV4_MAKE(192,168,1,1) -> 0xC0A80101)
#define XYOS_IPV4_MAKE(a, b, c, d) \
    ((static_cast<UINT32>((a) & 0xFFU) << 24) | \
     (static_cast<UINT32>((b) & 0xFFU) << 16) | \
     (static_cast<UINT32>((c) & 0xFFU) << 8)  | \
     (static_cast<UINT32>((d) & 0xFFU)))

#define XYOS_IPV4_ANY                       0x00000000U         ///< 0.0.0.0
#define XYOS_IPV4_LOOPBACK                  0x7F000001U         ///< 127.0.0.1
#define XYOS_IPV4_BROADCAST                 0xFFFFFFFFU         ///< 255.255.255.255

/**
 * @struct XYOS_SOCKADDR
 * @brief XyOS 统一双栈 (IPv4 / IPv6) 套接字端点地址结构体 (固定 28 字节)
 */
struct XYOS_SOCKADDR {
    UINT16 Family;          ///< 地址族: XYOS_AF_INET (2) 或 XYOS_AF_INET6 (23)
    UINT16 Port;            ///< 端口号 (主机字节序，如 80、443、8080)
    UINT32 Ipv4Addr;        ///< IPv4 地址 (主机字节序，如 XYOS_IPV4_MAKE(192,168,1,188))
    UINT8  Ipv6Addr[16];    ///< IPv6 128 位地址 (网络字节序 16 字节，如 fe80::... 或 2408:...)
    UINT32 ScopeId;         ///< IPv6 作用域 / 网卡接口索引 (默认 0)
};

/**
 * @brief Socket 异步事件回调函数原型
 * @param[in] Socket               触发事件的受控 Socket 句柄（对于 ACCEPT 事件为监听 Socket；对于 RX_DATA 为收包 Socket）
 * @param[in] AcceptedClientSocket 当 EventType == XYOS_SOCK_EVT_ACCEPT 时，为内核自动签发的新客户端连接 Socket 句柄；其余事件为 0
 * @param[in] EventType            事件类型 (`XYOS_SOCK_EVT_ACCEPT` / `CONNECTED` / `RX_DATA` / `CLOSED`)
 * @param[in] PeerAddr             对端 IPv4/IPv6 地址与端口指针
 * @param[in] DataBuffer           当 EventType == XYOS_SOCK_EVT_RX_DATA 时指向接收到的数据载荷；其余事件为 nullptr
 * @param[in] DataLength           接收到的数据字节数
 * @param[in] UserContext          注册回调时传入的驱动自定义上下文指针
 */
typedef void (*XYOS_SOCKET_CALLBACK)(
    XYOS_SOCKET_HANDLE   Socket,
    XYOS_SOCKET_HANDLE   AcceptedClientSocket,
    UINT32               EventType,
    const XYOS_SOCKADDR* PeerAddr,
    const void*          DataBuffer,
    UINT32               DataLength,
    void*                UserContext
);

/**
 * @struct XYOS_WIFI_AP_INFO
 * @brief 无线网卡扫描到的周边可用 Wi-Fi 热点详情 (固定 96 字节，供 XyWifiScan 返回)
 */
struct XYOS_WIFI_AP_INFO {
    CHAR8  Ssid[64];            ///< Wi-Fi 名称 (UTF-8/ASCII，如 "小坤"、"Xiaomi_5G")
    UINT8  Bssid[6];            ///< 路由器无线 AP MAC 地址 (BSSID)
    UINT8  Band;                ///< 频段: XYOS_WIFI_BAND_2_4GHZ (1=2.4G) 或 XYOS_WIFI_BAND_5GHZ (2=5G)
    UINT8  Channel;             ///< 无线信道号 (如 2.4G 的 1/6/11，或 5G 的 36/44/149)
    INT8   RssiDbm;             ///< 信号强度 dBm (如 -36 极强, -55 良好, -82 较弱)
    UINT8  SignalQuality;       ///< 信号质量百分比 (0 ~ 100%)
    UINT8  SecurityType;        ///< 加密方式: XYOS_WIFI_SEC_OPEN / WPA2_PSK / WPA3_SAE
    UINT8  IsConnected;         ///< 1=当前已关联到此 Wi-Fi 热点, 0=未关联
    UINT8  IsSavedProfile;      ///< 1=已在 \EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini 中持久保存密码
    UINT8  Reserved[3];         ///< 对齐保留
    UINT32 MaxRateMbps;         ///< 最大物理层协商速率 (如 Wi-Fi 6 5G 为 1201 Mbps, 2.4G 为 574 Mbps)
};

/**
 * @struct XYOS_NET_STATUS_INFO
 * @brief XyOS 内核网络协议栈、AIC8800D80 Wi-Fi 6 网卡与本地/公网 IPv4+IPv6 运行状态画像
 */
struct XYOS_NET_STATUS_INFO {
    UINT8  IsStackReady;        ///< 1=内核网络协议栈 (ARP/IPv4/IPv6/ICMP/UDP/TCP/Socket) 已就绪
    UINT8  IsAdapterPresent;    ///< 1=已绑定 AIC8800D80 (0xA69C:0x8D81 MI_02) 硬件通道
    UINT8  IsWifiAssociated;    ///< 1=已完成 WPA2-PSK 密钥派生并成功关联至目标 Wi-Fi
    UINT8  UseDhcp;             ///< 1=启用 DHCP 自动获取路由器分配 IP, 0=静态 IP 配置
    UINT8  AdapterSlotId;       ///< 绑定的 xHCI USB Slot ID (如 Slot #7)
    UINT8  InterfaceNumber;     ///< 绑定的 USB 接口号 (MI_02 = 2)
    UINT8  BulkInEp;            ///< 数据接收端点 (0x81)
    UINT8  BulkOutEp;           ///< 数据发送端点 (0x01)
    UINT8  MsgInEp;             ///< 命令接收端点 (0x82)
    UINT8  MsgOutEp;            ///< 命令发送端点 (0x02)
    UINT8  MacAddress[6];       ///< 本机物理 MAC 地址 (如 A6:9C:88:20:01:03)
    UINT8  Bssid[6];            ///< 当前关联的无线路由器 AP BSSID
    UINT8  Band;                ///< 当前连接频段: 1=2.4GHz, 2=5GHz
    UINT8  Channel;             ///< 当前工作信道 (如 6 或 36/149)
    INT8   RssiDbm;             ///< 无线信号强度 (dBm, 如 -38)
    UINT8  SignalQuality;       ///< 信号质量百分比 (0 ~ 100%)
    UINT32 ConnectivityFlags;   ///< 连通状态掩码 (XYOS_NET_CONN_LAN_IPV4 | XYOS_NET_CONN_WAN_IPV4 | WAN_IPV6)
    UINT32 LocalIpv4;           ///< 路由器分配的本地局域网 IPv4 地址 (主机序, 如 192.168.1.188)
    UINT32 NetmaskIpv4;         ///< 子网掩码 (主机序, 如 255.255.255.0)
    UINT32 GatewayIpv4;         ///< 默认网关 (主机序, 如 192.168.1.1)
    UINT32 DnsIpv4;             ///< 首选 DNS 服务器 (主机序, 如 223.5.5.5)
    UINT32 PublicIpv4;          ///< 公网出口 IPv4 地址 (主机序, 未连公网时为 0)
    UINT8  LocalIpv6[16];       ///< 本地链路 IPv6 Link-Local 地址 (fe80::/64)
    UINT8  PublicIpv6[16];      ///< 路由器 SLAAC/DHCPv6 分配的全局公网 IPv6 地址 (2408:.../64)
    CHAR8  Ssid[64];            ///< 当前连接的 Wi-Fi 名称 (未连接时为空字符串 "")
    UINT8  Wpa2Pmk[32];         ///< IEEE 802.11i PBKDF2-HMAC-SHA1 (4096轮) 派生出的 256-bit WPA2-PSK 主密钥
    UINT64 TxPackets;           ///< 累计发送数据包数
    UINT64 RxPackets;           ///< 累计接收数据包数
    UINT64 TxBytes;             ///< 累计发送字节数
    UINT64 RxBytes;             ///< 累计接收字节数
    UINT32 ActiveSockets;       ///< 当前活动的受控 Socket 句柄总数
    UINT32 SavedProfileCount;   ///< \EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini 中已持久保存的 Wi-Fi 数量
};

/**
 * @name HTTP / HTTPS 客户端请求方法与配置标志 (供 HttpMgr.efi [海拔 55000] 使用)
 * @{
 */
#define XYOS_HTTP_METHOD_GET            0U          ///< HTTP GET 请求
#define XYOS_HTTP_METHOD_POST           1U          ///< HTTP POST 请求
#define XYOS_HTTP_METHOD_PUT            2U          ///< HTTP PUT 请求
#define XYOS_HTTP_METHOD_DELETE         3U          ///< HTTP DELETE 请求
#define XYOS_HTTP_METHOD_HEAD           4U          ///< HTTP HEAD 请求

#define XYOS_HTTP_FLAG_VERIFY_NONE      0x00000000U ///< 默认完成完整 ECDHE/RSA + AES-GCM TLS 加密握手 (跳过本地 CA 根证书链强校验)
#define XYOS_HTTP_FLAG_VERIFY_REQUIRED  0x00000001U ///< 强制校验服务器 X.509 证书链
#define XYOS_HTTP_FLAG_FOLLOW_REDIRECT  0x00000002U ///< 自动跟随 301/302/307/308 重定向 (如 http://www.qq.com -> https://www.qq.com/)
/** @} */

/**
 * @struct XYOS_HTTP_REQUEST
 * @brief XyOS 内核 HTTP / HTTPS 通用请求描述符 (供 XyHttpRequest 调用)
 */
struct XYOS_HTTP_REQUEST {
    const CHAR8* Url;               ///< 完整 URL (支持 "http://..." 或 "https://..."，如 "https://www.qq.com/")
    UINT32       Method;            ///< 请求方法 (XYOS_HTTP_METHOD_GET / POST / PUT / DELETE / HEAD)
    UINT32       Flags;             ///< 请求标志 (XYOS_HTTP_FLAG_FOLLOW_REDIRECT 等)
    const CHAR8* CustomHeaders;     ///< 可选附加 HTTP 请求头 (以 "\r\n" 分隔，无则传 nullptr)
    const CHAR8* ContentType;       ///< 可选 Content-Type (如 "application/json; charset=utf-8"，无则传 nullptr)
    const void*  Body;              ///< 可选请求体缓冲区指针 (POST/PUT 时使用)
    UINT32       BodyLength;        ///< 请求体字节长度
    UINT32       TimeoutMs;         ///< 超时时间 (毫秒，传 0 默认 8000ms)
};

/**
 * @struct XYOS_HTTP_RESPONSE
 * @brief XyOS 内核 HTTP / HTTPS 通用响应描述符 (由 HttpMgr.efi [海拔 55000] 填充返回)
 */
struct XYOS_HTTP_RESPONSE {
    UINT32 StatusCode;              ///< HTTP 状态码 (如 200 OK, 301/302 Redirect, 404 Not Found)
    UINT8  IsHttps;                 ///< 1=使用 TLS (HTTPS) 加密传输, 0=明文 HTTP
    UINT8  TlsVersionMajor;         ///< TLS 主版本 (如 3)
    UINT8  TlsVersionMinor;         ///< TLS 次版本 (如 3 代表 TLS 1.2, 4 代表 TLS 1.3)
    UINT8  RedirectCount;           ///< 实际发生的 301/302 重定向跳转次数
    CHAR8  CipherSuite[64];         ///< 协商成功的 TLS 密码套件名称 (如 "TLS-ECDHE-RSA-WITH-AES-128-GCM-SHA256")
    CHAR8  ContentType[64];         ///< 响应头中的 Content-Type
    CHAR8  ServerCertSubject[128];  ///< HTTPS 服务器 X.509 证书主题摘要 (由 XyMbedTLS x509_crt 解析提取)
    CHAR8  ResponseHeaders[1024];   ///< 原始响应头文本摘要
    void*  BodyBuffer;              ///< [调用方提供] 接收响应正文的缓冲区指针
    UINT32 BodyBufferCapacity;      ///< [调用方提供] BodyBuffer 的最大容量字节数
    UINT32 BodyLength;              ///< [返回] 实际写入 BodyBuffer 的正文字节数
    UINT32 TotalContentLength;      ///< [返回] 服务器声明或实际传输的完整正文字节数
    UINT32 ElapsedMs;               ///< [返回] 本次 HTTP/HTTPS 请求总耗时 (毫秒)
};

// =========================================================================
// [新增对齐内核 ABI] 设备归属、Post-Exit 海拔上限与统一 BugCheck 结构
// =========================================================================
#define XYOS_ALTITUDE_POST_PLUGIN   10000U
#define XYOS_BUGCHECK_FLAG_EX       0x00000001U

enum class XyDeviceOwner : UINT8 {
    GuestVisible  = 0,
    HostExclusive = 1
};

#pragma pack(push, 1)
struct XYOS_PCI_DEVICE_INFO {
    UINT16        Bus;
    UINT16        Device;
    UINT16        Function;
    UINT16        VendorId;
    UINT16        DeviceId;
    UINT8         ClassCode;
    UINT8         SubClass;
    UINT8         ProgIf;
    UINT64        BarBase[6];
    XyDeviceOwner Owner;
};
#pragma pack(pop)

struct XYOS_PANIC_INFO {
    UINT32       StructSize;
    UINT32       StopCode;
    UINT32       ApicId;
    UINT32       Flags;
    UINT64       Param1;
    UINT64       Param2;
    UINT64       Param3;
    UINT64       Param4;
    const CHAR8* BlameModule;
    const CHAR8* PanicText;
};

typedef void (*XYOS_BUGCHECK_CALLBACK)(const XYOS_PANIC_INFO* PanicInfo, void* Context);
typedef void (*XYOS_EBS_CALLBACK)(void* Context);

#pragma pack(pop)

// =============================================================================
// [板块 4] 编译期 ABI 锁定（防止上面那次 84 / 88 事故再次发生）
// =============================================================================

#ifdef __cplusplus
/**
 * @name ABI 编译期护栏
 * @brief 任何导致结构体尺寸漂移的改动都会在这里**编译失败**，而不是在
 *        内核里以"通信静默失灵"的形式暴露。
 *
 * 期望值来源：内核侧 `xyoskrnl` 使用未加 pack 的同一份结构体定义。
 * - `XYOS_IRP`            : 88  = 4+4+8+4+(4 pad)+8+4+4+8+8+32
 * - `XYOS_DRIVER_OBJECT`  : 632 = 8*5 + 64 + 8 + 8*32 + 8 + 8*32
 * @{
 */
static_assert(sizeof(XYOS_IRP) == 88,
              "XYOS_IRP 尺寸漂移！内核侧按自然对齐得到 88 字节，"
              "若此处不为 88 说明有人在头文件里加了 pack 或改了字段类型，"
              "驱动与内核的 Status/UserContext 偏移将不再一致。");

static_assert(sizeof(XYOS_DRIVER_OBJECT) == 632,
              "XYOS_DRIVER_OBJECT 尺寸漂移！内核按 632 字节分配该结构体，"
              "尺寸变化会让 StructSize 校验或 Reserved 扩展池失效。");

static_assert(sizeof(XYOS_STATUS) == 8, "XYOS_STATUS 必须是 64 位。");
static_assert(sizeof(XYOS_HANDLE) == 8, "XYOS_HANDLE 必须是 64 位不透明句柄。");
static_assert(XYOS_IRP_MJ_MAXIMUM == 32, "分发通道上限被架构锁死在 32。");
/** @} */
#endif // __cplusplus