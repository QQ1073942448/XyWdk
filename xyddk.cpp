/**
 * @file xyddk.cpp
 * @brief XyWdk 的实现层：驱动入口垫片 + 39 个 API 包装函数
 *
 * @details
 * ============================================================================
 * 【这个文件解决的两个问题】
 * ============================================================================
 *
 * 问题一：加载器只认一个入口名。
 *   内核的 LdrMgr 在装载 PE 之后，只会去找导出名为 `GsXyDriverEntry`
 *   的符号，找不到就直接拒绝加载（日志："驱动未导出 GsXyDriverEntry！
 *   拒绝执行游离代码"）。但第三方作者当然不希望自己的入口函数被强制
 *   起名叫 `GsXyDriverEntry` —— 这个名字既难记，也不符合任何常规约定。
 *   解决办法就是本文件里的垫片：`GsXyDriverEntry` 由 SDK 提供，
 *   它做完安全检查后转调作者的 `XyDriverEntry`。作者永远不需要知道
 *   `GsXyDriverEntry` 的存在。
 *
 * 问题二：每次调用都要传身份句柄。
 *   内核的每一个导出函数第一个参数都是 `XYOS_HANDLE Caller`，
 *   这是内核签发、用于反查模块权限的凭证。如果让驱动自己填，
 *   驱动只要填内核自己的句柄就拿到了最高权限 —— 整套权限体系失效。
 *   因此本文件在入口处把内核下发的句柄藏进 `g_XyMyHandle`，
 *   之后每个包装函数自动把它塞成第一个实参。驱动作者的函数签名里
 *   根本不存在这个参数，也就无从伪造。
 *
 * ============================================================================
 * 【调用链全景】
 * ============================================================================
 *
 * @verbatim
 *   LdrMgr 加载驱动 PE
 *        |
 *        v
 *   GsXyDriverEntry            <- 本文件；三道防线
 *        |
 *        v
 *   XyDriverEntry              <- 第三方作者实现
 *        |
 *        v
 *   XyAllocatePool(...)        <- 作者调用，签名里没有 Caller
 *        |
 *        v
 *   XySysAllocatePool(g_XyMyHandle, ...)   <- 本文件注入句柄
 *        |
 *        v
 *   IAT 槽 -> LdrMgr 按名字解析 -> 内核 Proxy_AllocatePool
 * @endverbatim
 *
 * @copyright Copyright (c) XyOS Core Team. All rights reserved.
 * @version 1.0.0 (VMI Memory Engine Edition)
 */

#include "xyddk.h"
#include <stdarg.h>

/* =========================================================================
 * [ 编译期开关 ]
 * ========================================================================= */

/**
 * @def XYWDK_IMPORT
 * @brief `XySys*` 导入符号的声明修饰符
 *
 * @details
 * 正常构建时展开为 `__declspec(dllimport)`，告诉链接器这些符号来自
 * 外部，请生成一条 IAT 引用，具体地址在加载时由 LdrMgr 填入。
 *
 * 定义 `XYWDK_HOST_TEST` 时展开为空 —— 这样宿主侧的白盒测试程序
 * 可以自带一份 `XySys*` 的 mock 实现并直接链接本文件，
 * 从而在 Windows 用户态下验证"三道防线"和"句柄注入"是否正确，
 * 不需要真的跑进 XyOS 内核。
 */
#ifdef XYWDK_HOST_TEST
#  define XYWDK_IMPORT
#else
#  define XYWDK_IMPORT __declspec(dllimport)
#endif

/**
 * @def XYOS_KERNEL_VERSION_CURRENT
 * @brief 本 SDK 编译时假定的内核主干版本号（0x00020000 = v2.0.0：含双模文件系统与内核网络协议栈）
 *
 * @details
 * 这是"驱动侧要求的最低内核版本"。加载时会拿它和
 * `DriverObject->KernelVersion`（内核自己声明的版本）比对，
 * 内核更老就拒绝加载。
 *
 * 【为什么要用 `<` 比较而不是 `!=`】
 *   驱动的诉求是"内核至少要够新"。如果写成 `!=`，那么内核升级到
 *   v1.1 之后，所有按 v1.0 编译的驱动都会突然无法加载 —— 明明
 *   新内核完全兼容旧驱动。用 `<` 表达的是"向下兼容、向上要求"，
 *   这才是版本校验应有的语义。
 */
#ifndef XYOS_KERNEL_VERSION_CURRENT
#define XYOS_KERNEL_VERSION_CURRENT 0x00020300ULL
#endif


/* =========================================================================
 * [ 1. 全局身份凭证 ]
 * ========================================================================= */

/**
 * @brief 由内核签发、在本驱动加载时截获的身份句柄
 *
 * @details
 * 初值 0 表示"尚未完成握手"。任何在 `GsXyDriverEntry` 之前就调用的
 * 包装函数都会把 0 传下去，内核侧的 Caller 校验会直接拒绝 ——
 * 这正是期望的行为：没通过加载流程的代码不该有任何权限。
 *
 * @note 用 `static` 而非全局导出，是因为这个值绝对不能出现在符号表里。
 *       一旦某个恶意模块能通过 `GetProcAddress` 之类的手段读到它，
 *       就等于偷到了本驱动的身份。`static` 让它只在本编译单元可见。
 */
static XYOS_HANDLE g_XyMyHandle = 0;


/* =========================================================================
 * [ 2. 第三方业务入口的提前声明 ]
 * ========================================================================= */

/**
 * @brief 第三方驱动作者实现的真实业务入口
 *
 * @details
 * 这个名字和签名是 XyWdk 与作者之间唯一的约定。实现者可以写
 * `extern "C" XYOS_STATUS __cdecl XyDriverEntry(...)`，
 * 也可以用 `XYOS_INIT` 宏（它展开后还额外带上 `__declspec(dllexport)`）。
 *
 * @param DriverObject 内核构建并传入的驱动对象，包含身份句柄、结构体尺寸、
 *                     内核版本、以及 32 个 `MajorFunction` 分发槽位。
 *
 * @return XYOS_STATUS 返回 `XYOS_SUCCESS`(0) 表示加载成功；任何非 0 值
 *         会让加载器中止并回滚（驱动镜像被卸载）。
 *
 * @warning 加载器在调用返回后还会检查 `DriverObject->DriverUnload`
 *          是否为空，为空同样拒载。因此作者必须注册卸载回调。
 *
 * @par 为什么这里会有两个分支
 *      STATIC 形态下这个符号**故意**保持未定义。谁定义它？驱动作者。
 *      这样一来，作者忘了写 `XyDriverEntry` 时链接器会当场甩一条
 *      LNK2019 —— 这是最好的提示，比运行期"驱动加载失败"强得多。
 *
 *      但 SHARED 形态（`XYWDK_SELF_CONTAINED`）必须当场 link 出一个
 *      完整 DLL，链接器在这一步就要把所有符号找齐，39 个内核导入
 *      加这个入口，一个都不能少。所以只有在这种形态下才补一个
 *      实事求是的空实现：**没有驱动挂在我身上，我永远返回失败**。
 *
 *      这个空实现刻意不带 `__declspec(dllexport)`，也不在
 *      `XyWdk.def` 里 —— 它不属于对外契约。
 */
#if defined(XYWDK_SELF_CONTAINED)
extern "C" XYOS_STATUS __cdecl XyDriverEntry(XYOS_DRIVER_OBJECT* DriverObject)
{
    /* 独立编译成 DLL 时没有业务入口可转交。返回失败是唯一诚实的答案：
       XYOS_SUCCESS 会让加载器以为加载成功并去检查 DriverUnload，
       而这里连 DriverObject 的语义都不该由我们来担保。 */
    (void)DriverObject;
    return XYOS_UNSUCCESSFUL;
}
#else
extern "C" XYOS_STATUS __cdecl XyDriverEntry(XYOS_DRIVER_OBJECT* DriverObject);
#endif


/* =========================================================================
 * [ 3. 官方强制垫片入口 ]
 * ========================================================================= */

/**
 * @brief 加载器唯一认可的 PE 入口点，负责身份截获与三道安全防线
 *
 * @details
 * 这个函数是 XyWdk 与内核 LdrMgr 之间的契约。它做四件事，顺序不可调换：
 *
 * @verbatim
 *   ① 空指针 / 空句柄拦截
 *   ② 结构体尺寸校验（防旧内核加载新驱动）
 *   ③ 内核版本校验（防缺乏 API 的旧内核加载驱动）
 *   ④ 截获句柄 -> 转交 XyDriverEntry
 * @endverbatim
 *
 * 【为什么 ① 必须放在最前面】
 *   ②③ 都要解引用 `DriverObject->StructSize` 和 `DriverObject->KernelVersion`。
 *   如果 `DriverObject` 本身是空指针，②③ 会在校验发生之前就触发 #PF ——
 *   而且是在驱动的入口点上崩溃，加载器没有任何机会优雅回滚。
 *   因此判空必须是第一条语句。
 *
 * 【为什么 ② 用 `<` 而不是 `!=`】
 *   内核传入的 `StructSize` 是**内核那边**编译出来的
 *   `sizeof(XYOS_DRIVER_OBJECT)`。如果内核比驱动新，它的大小会更大
 *   （尾部追加了新字段），此时旧驱动仍然应当能正常工作 —— 它只用
 *   前 632 字节，多出来的部分它不认识也不会碰。所以 `StructSize > 我期望的`
 *   是安全的，只有 `<` 才危险：那意味着驱动要去访问内核根本没分配的内存。
 *
 * 【为什么 ③ 也必要，明明 ② 已经校验了尺寸】
 *   尺寸只反映结构体布局，不反映**行为**。内核可能保持了结构体大小不变，
 *   但删掉了某个导出函数，或者改变了某个函数的语义。版本号是唯一能
 *   表达"这一批 API 从哪个版本开始存在"的信息。
 *
 * @param[in] DriverObject 内核构建并传入的驱动对象。不可为 nullptr。
 *
 * @return XYOS_STATUS 三道防线全部通过且 `XyDriverEntry` 返回成功时
 *         返回 0；否则返回 `XYOS_UNSUCCESSFUL`。
 *
 * @warning 本函数是 `__declspec(dllexport)` 的。在构建静态库
 *          (`XyWdk.lib`) 时这个修饰符无意义也不会报错，但符号会被
 *          保留在库中 —— 这是必需的，因为 LdrMgr 就是靠这个名字
 *          在最终 PE 的导出表里找到入口的。
 */
extern "C" __declspec(dllexport) XYOS_STATUS __cdecl GsXyDriverEntry(XYOS_DRIVER_OBJECT* DriverObject)
{
    /* ---------------------------------------------------------------------
     * [防线 1] 空指针与空句柄拦截
     * ------------------------------------------------------------------- */
    if (DriverObject == nullptr || DriverObject->DriverHandle == 0)
    {
        /* 内核没给我们有效上下文，后续任何解引用都会踩空。
           此时不能调用 XyDbgPrint 之类 —— g_XyMyHandle 还是 0，
           内核会拒绝这条日志。只能直接返回失败。 */
        return XYOS_UNSUCCESSFUL;
    }

    /* ---------------------------------------------------------------------
     * [防线 2] 结构体尺寸校验
     * ------------------------------------------------------------------- */
    if (DriverObject->StructSize < sizeof(XYOS_DRIVER_OBJECT))
    {
        /* 内核传进来的结构体比本驱动编译时认定的还小，说明内核是旧版。
           如果继续走下去，驱动读到 Reserved 字段或更靠后的成员时会越界。 */
        return XYOS_UNSUCCESSFUL;
    }

    /* ---------------------------------------------------------------------
     * [防线 3] 内核版本校验
     * ------------------------------------------------------------------- */
    if (DriverObject->KernelVersion < XYOS_KERNEL_VERSION_CURRENT)
    {
        /* 结构体尺寸够了，但内核版本太老，可能缺少驱动所需的 API 语义。
           例如 v1.0 的 VMI 引擎还不支持大页翻译，用新驱动去调只会拿到 0。 */
        return XYOS_UNSUCCESSFUL;
    }

    /* ---------------------------------------------------------------------
     * [业务交接] 截获身份凭证并点火
     * ------------------------------------------------------------------- */
    g_XyMyHandle = DriverObject->DriverHandle;

    /* 原封不动转交控制权。作者会在这里注册线程、挂符号链接、挂 ISR。 */
    return XyDriverEntry(DriverObject);
}


/* =========================================================================
 * [ 4. 内核导出函数的导入声明 ]
 * ========================================================================= */

/**
 * @details
 * 下面这 39 个 `XySys*` 是内核 `g_ApiExportMap` 白名单里的正式导出名
 * （权威来源：`xyoskrnl\proxy_core.cpp` 的 `g_ApiExportMap` 初始化）。
 *
 * 每一条都必须与内核侧的 `Proxy_*` 签名**逐字节一致** —— 参数的个数、
 * 顺序、宽度只要错一个，内核读到的就是栈上的垃圾数据。这类错误不会
 * 在编译期或链接期暴露，表现是"函数能调用，但行为随机"。
 * 因此下面每一条都标注了对应内核 `XYOS_*_API` 接口表里的槽位，
 * 修改时请与 `xyoskrnlLib\bin\include\xyos_bus.h` 对照。
 *
 * @warning 【历史事故记录】`XySysConnectInterrupt` 曾经漏掉了第 6 个
 *          参数 `TargetApicId`（内核侧一直是 6 个参数）。x64 调用约定下
 *          第 5 个及之后的参数走栈传递，本侧少传一个并不会让编译器报错，
 *          被调用方会从 `[rsp+0x28]` 读到一个未初始化的值当作目标核心 ID。
 *          症状：ISR 有时能触发有时不能，内核日志里的绑核信息每次都不同。
 *          现已修正为 6 个参数。
 *
 * @note 参数里的 `XYOS_HANDLE Caller` 全部由包装函数注入 `g_XyMyHandle`，
 *       第三方代码永远看不到也不需要它。
 */
extern "C"
{
    /* ---- XYOS_MEMORY_API ---- */
    XYWDK_IMPORT void* XySysAllocatePool(XYOS_HANDLE Caller, UINT64 Size);
    XYWDK_IMPORT void  XySysFreePool(XYOS_HANDLE Caller, void* Ptr);
    XYWDK_IMPORT void* XySysAllocateAlignedPool(XYOS_HANDLE Caller, UINT64 Size, UINT64 Alignment);

    /* ---- XYOS_TASK_API ---- */
    XYWDK_IMPORT void   XySysSleep(XYOS_HANDLE Caller, UINT64 Milliseconds);
    XYWDK_IMPORT void   XySysYield(XYOS_HANDLE Caller);
    XYWDK_IMPORT void   XySysStallExecution(XYOS_HANDLE Caller, UINT32 Microseconds);
    XYWDK_IMPORT UINT64 XySysGetCurrentTid(XYOS_HANDLE Caller);
    XYWDK_IMPORT UINT64 XySysCreateThread(XYOS_HANDLE Caller, void (*EntryPoint)(void*), void* ContextParam, UINT32 AffinedApicId, UINT32 Priority);
    XYWDK_IMPORT void   XySysSuspendThread(XYOS_HANDLE Caller, UINT64 Tid);
    XYWDK_IMPORT void   XySysResumeThread(XYOS_HANDLE Caller, UINT64 Tid);

    /* ---- XYOS_CORE_API：日志 ---- */
    XYWDK_IMPORT void   XySysDbgPrint(XYOS_HANDLE Caller, const char* Format, va_list Args);

    /* ---- XYOS_DEV_API：硬件拓扑 ---- */
    XYWDK_IMPORT UINT32 XySysGetDeviceCount(XYOS_HANDLE Caller);
    XYWDK_IMPORT bool   XySysGetDeviceInfo(XYOS_HANDLE Caller, UINT32 Index, UINT16* Bus, UINT16* Dev, UINT16* Func, UINT16* VendorId, UINT16* DeviceId, UINT8* ClassCode, UINT8* SubClass, UINT8* Owner, UINT64 OutBarBase[6]);

    /* ---- XYOS_DEV_API：PCIe 配置穿透 ---- */
    XYWDK_IMPORT UINT32 XySysReadConfig32(XYOS_HANDLE Caller, UINT16 Bus, UINT16 Dev, UINT16 Func, UINT16 Offset);
    XYWDK_IMPORT void   XySysWriteConfig32(XYOS_HANDLE Caller, UINT16 Bus, UINT16 Dev, UINT16 Func, UINT16 Offset, UINT32 Value);

    /* ---- XYOS_IDT_API：中断向量 ---- */
    XYWDK_IMPORT UINT32 XySysAllocateFreeVector(XYOS_HANDLE Caller, UINT32 TargetApicId);
    XYWDK_IMPORT XYOS_STATUS XySysConnectInterrupt(XYOS_HANDLE Caller, UINT32 Vector, XYOS_ISR_CALLBACK Isr, UINT32 Altitude, UINT64 DeviceId, UINT32 TargetApicId);
    XYWDK_IMPORT void   XySysDisconnectInterrupt(XYOS_HANDLE Caller, UINT32 Vector);

    /* ---- XYOS_CORE_API：IRQL 与 SEH 基石 ---- */
    XYWDK_IMPORT UINT8  XySysRaiseIrql(XYOS_HANDLE Caller, UINT8 newIrql);
    XYWDK_IMPORT void   XySysLowerIrql(XYOS_HANDLE Caller, UINT8 oldIrql);
    XYWDK_IMPORT UINT64 XySysEnterCriticalSection(XYOS_HANDLE Caller, void* ctx);
    XYWDK_IMPORT void   XySysLeaveCriticalSection(XYOS_HANDLE Caller, UINT64 old_rflags);
    XYWDK_IMPORT void   XySysExecuteGuardedCode(XYOS_HANDLE Caller, void* Context, void(__cdecl* Thunk)(void*), UINT64* pSafeRip, UINT64* pSafeRsp);

    /* ---- XYOS_MMU_API：DMA 属性与 TLB ---- */
    XYWDK_IMPORT bool   XySysMapMemoryAsDma(XYOS_HANDLE Caller, UINT64 PhysicalAddress, UINT64 Size, bool WriteCombining);
    XYWDK_IMPORT void   XySysUnmapMemoryAsDma(XYOS_HANDLE Caller, UINT64 PhysicalAddress, UINT64 Size);
    XYWDK_IMPORT void   XySysFlushTlbAll(XYOS_HANDLE Caller);
    XYWDK_IMPORT void   XySysFlushTlbTarget(XYOS_HANDLE Caller, UINT32 TargetApicId);

    /* ---- XYOS_VMI_API：内存漫游（10 个，终端控制类接口刻意不导出） ---- */
    XYWDK_IMPORT bool   XySysVmiReadMemory(XYOS_HANDLE Caller, UINT64 GuestCr3, UINT64 GuestVa, void* Buffer, UINT64 Size);
    XYWDK_IMPORT bool   XySysVmiWriteMemory(XYOS_HANDLE Caller, UINT64 GuestCr3, UINT64 GuestVa, const void* Buffer, UINT64 Size);
    XYWDK_IMPORT UINT64 XySysVmiTranslateVaToPa(XYOS_HANDLE Caller, UINT64 GuestCr3, UINT64 GuestVa);
    XYWDK_IMPORT bool   XySysVmiReadGuestKernel(XYOS_HANDLE Caller, UINT64 GuestVa, void* Buffer, UINT64 Size);
    XYWDK_IMPORT bool   XySysVmiWriteGuestKernel(XYOS_HANDLE Caller, UINT64 GuestVa, const void* Buffer, UINT64 Size);
    XYWDK_IMPORT UINT64 XySysVmiGetEprocessBase(XYOS_HANDLE Caller, UINT32 ProcessId);
    XYWDK_IMPORT UINT64 XySysVmiGetEprocessByName(XYOS_HANDLE Caller, const char* ProcessName);
    XYWDK_IMPORT UINT64 XySysVmiGetProcessCr3(XYOS_HANDLE Caller, UINT64 EprocessVa);
    XYWDK_IMPORT UINT32 XySysVmiGetProcessIdByName(XYOS_HANDLE Caller, const char* ProcessName);
    XYWDK_IMPORT UINT64 XySysVmiGetModuleBaseByName(XYOS_HANDLE Caller, UINT32 TargetPid, const char* ModuleName);

    /* ---- XYOS_CORE_API：符号链接 ---- */
    XYWDK_IMPORT XYOS_STATUS XySysCreateSymbolicLink(XYOS_HANDLE Caller, const char* LinkName, XYOS_DRIVER_OBJECT* DriverObject);
    XYWDK_IMPORT void        XySysDeleteSymbolicLink(XYOS_HANDLE Caller, const char* LinkName);

    /* ---- XYOS_XHCI_API：裸机 xHCI 查询与非系统盘外设 USB 传输 ---- */
    XYWDK_IMPORT bool   XySysXhciIsControllerReady(XYOS_HANDLE Caller);
    XYWDK_IMPORT bool   XySysXhciGetControllerInfo(XYOS_HANDLE Caller, XYOS_XHCI_CONTROLLER_INFO* OutInfo);
    XYWDK_IMPORT UINT32 XySysXhciGetUsbDeviceCount(XYOS_HANDLE Caller);
    XYWDK_IMPORT bool   XySysXhciGetUsbDeviceInfo(XYOS_HANDLE Caller, UINT32 Index, XYOS_USB_DEVICE_INFO* OutInfo);
    XYWDK_IMPORT bool   XySysXhciIsMassStorageReady(XYOS_HANDLE Caller);
    XYWDK_IMPORT bool   XySysXhciGetStorageInfo(XYOS_HANDLE Caller, XYOS_XHCI_STORAGE_INFO* OutInfo);
    XYWDK_IMPORT bool   XySysXhciControlTransfer(XYOS_HANDLE Caller, UINT8 SlotId, UINT8 BmRequestType, UINT8 BRequest, UINT16 WValue, UINT16 WIndex, void* DataBuffer, UINT16 DataLength, bool DirectionIn);
    XYWDK_IMPORT bool   XySysXhciBulkTransfer(XYOS_HANDLE Caller, UINT8 SlotId, bool DirectionIn, void* DataBuffer, UINT32 TransferLength, UINT32 TimeoutMs);

    /* ---- XYOS_FS_API：受主内核 xyoskrnl (proxy_fs) 审查统管的受控文件句柄与目录子系统 ---- */
    XYWDK_IMPORT bool             XySysFsIsReady(XYOS_HANDLE Caller);
    XYWDK_IMPORT bool             XySysFsGetVolumeInfo(XYOS_HANDLE Caller, XYOS_FS_VOLUME_INFO* OutInfo);
    XYWDK_IMPORT XYOS_FILE_HANDLE XySysFsOpenFile(XYOS_HANDLE Caller, const char* Path, UINT32 DesiredAccess, UINT32 ShareMode, UINT32 CreationDisposition);
    XYWDK_IMPORT bool             XySysFsCloseFile(XYOS_HANDLE Caller, XYOS_FILE_HANDLE FileHandle);
    XYWDK_IMPORT bool             XySysFsReadFileHandle(XYOS_HANDLE Caller, XYOS_FILE_HANDLE FileHandle, void* Buffer, UINT64 BytesToRead, UINT64* OutBytesRead);
    XYWDK_IMPORT bool             XySysFsWriteFileHandle(XYOS_HANDLE Caller, XYOS_FILE_HANDLE FileHandle, const void* Buffer, UINT64 BytesToWrite, UINT64* OutBytesWritten);
    XYWDK_IMPORT bool             XySysFsSeekFileHandle(XYOS_HANDLE Caller, XYOS_FILE_HANDLE FileHandle, INT64 Offset, UINT32 Origin, UINT64* OutNewOffset);
    XYWDK_IMPORT bool             XySysFsGetFileSizeHandle(XYOS_HANDLE Caller, XYOS_FILE_HANDLE FileHandle, UINT64* OutSize);
    XYWDK_IMPORT bool             XySysFsFlushFileHandle(XYOS_HANDLE Caller, XYOS_FILE_HANDLE FileHandle);
    XYWDK_IMPORT bool             XySysFsQueryFileHandleInfo(XYOS_HANDLE Caller, XYOS_FILE_HANDLE FileHandle, XYOS_FILE_HANDLE_INFO* OutInfo);
    XYWDK_IMPORT bool             XySysFsFileExists(XYOS_HANDLE Caller, const char* Path);
    XYWDK_IMPORT bool             XySysFsGetFileSize(XYOS_HANDLE Caller, const char* Path, UINT64* OutSize);
    XYWDK_IMPORT bool             XySysFsDeleteFile(XYOS_HANDLE Caller, const char* Path);
    XYWDK_IMPORT bool             XySysFsRenameFile(XYOS_HANDLE Caller, const char* OldPath, const char* NewPath);
    XYWDK_IMPORT bool             XySysFsCreateDirectory(XYOS_HANDLE Caller, const char* DirPath);
    XYWDK_IMPORT bool             XySysFsDeleteDirectory(XYOS_HANDLE Caller, const char* DirPath);
    XYWDK_IMPORT bool             XySysFsListDirectory(XYOS_HANDLE Caller, const char* DirPath, XYOS_FS_DIR_ENTRY* OutEntries, UINT32 MaxEntries, UINT32* OutCount);
    XYWDK_IMPORT bool             XySysFsFlush(XYOS_HANDLE Caller);

    /* ---- XYOS_FILE_API：双模 INI 配置文件读写 (兼容 UEFI 与 XyOS 运行期) ---- */
    XYWDK_IMPORT int  XySysIniGetStr(XYOS_HANDLE Caller, const char* Section, const char* Key, const char* DefValue, char* Buffer, int BufferSize, const char* Filename);
    XYWDK_IMPORT long XySysIniGetInt(XYOS_HANDLE Caller, const char* Section, const char* Key, long DefValue, const char* Filename);
    XYWDK_IMPORT int  XySysIniGetBool(XYOS_HANDLE Caller, const char* Section, const char* Key, int DefValue, const char* Filename);
    XYWDK_IMPORT bool XySysIniPutStr(XYOS_HANDLE Caller, const char* Section, const char* Key, const char* Value, const char* Filename);
    XYWDK_IMPORT bool XySysIniPutInt(XYOS_HANDLE Caller, const char* Section, const char* Key, long Value, const char* Filename);
    XYWDK_IMPORT bool XySysIniPutBool(XYOS_HANDLE Caller, const char* Section, const char* Key, int Value, const char* Filename);
    XYWDK_IMPORT bool XySysIniHasKey(XYOS_HANDLE Caller, const char* Section, const char* Key, const char* Filename);

    /* ---- XYOS_NET_API：受主内核 xyoskrnl (proxy_net) 审查统管的内核网络协议栈、Wi-Fi 动态扫描/持久化与事件驱动 Socket 子系统 (22 项) ---- */
    XYWDK_IMPORT bool               XySysNetIsReady(XYOS_HANDLE Caller);
    XYWDK_IMPORT bool               XySysNetGetStatus(XYOS_HANDLE Caller, XYOS_NET_STATUS_INFO* OutStatus);
    XYWDK_IMPORT bool               XySysNetGetConnectivityState(XYOS_HANDLE Caller, UINT32* OutConnectivityFlags);
    XYWDK_IMPORT bool               XySysNetScanWifi(XYOS_HANDLE Caller, XYOS_WIFI_AP_INFO* OutApList, UINT32 MaxCount, UINT32* OutCount);
    XYWDK_IMPORT bool               XySysNetConnectWifiEx(XYOS_HANDLE Caller, const char* Ssid, const char* KeyPassphrase, bool SaveProfileOnSuccess, UINT32 TimeoutMs);
    XYWDK_IMPORT bool               XySysNetConnectWifi(XYOS_HANDLE Caller, const char* Ssid, const char* KeyPassphrase);
    XYWDK_IMPORT bool               XySysNetDisconnectWifi(XYOS_HANDLE Caller);
    XYWDK_IMPORT bool               XySysNetDeleteWifiProfile(XYOS_HANDLE Caller, const char* Ssid);
    XYWDK_IMPORT bool               XySysNetConfigureIpv4(XYOS_HANDLE Caller, UINT32 LocalIp, UINT32 Netmask, UINT32 Gateway, UINT32 Dns, bool UseDhcp);
    XYWDK_IMPORT bool               XySysNetPingIpv4(XYOS_HANDLE Caller, UINT32 TargetIp, UINT32 TimeoutMs, UINT32* OutRttUs);
    XYWDK_IMPORT bool               XySysNetPollRx(XYOS_HANDLE Caller, UINT32 MaxPackets);
    XYWDK_IMPORT XYOS_SOCKET_HANDLE XySysSocketCreate(XYOS_HANDLE Caller, UINT32 Domain, UINT32 Type, UINT32 Protocol);
    XYWDK_IMPORT bool               XySysSocketClose(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle);
    XYWDK_IMPORT bool               XySysSocketBind(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle, const XYOS_SOCKADDR* LocalAddr);
    XYWDK_IMPORT bool               XySysSocketConnect(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle, const XYOS_SOCKADDR* RemoteAddr, UINT32 TimeoutMs);
    XYWDK_IMPORT bool               XySysSocketListen(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle, UINT32 Backlog);
    XYWDK_IMPORT XYOS_SOCKET_HANDLE XySysSocketAccept(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE ListenSocket, XYOS_SOCKADDR* OutPeerAddr, UINT32 TimeoutMs);
    XYWDK_IMPORT bool               XySysSocketRegisterCallback(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle, XYOS_SOCKET_CALLBACK Callback, void* UserContext);
    XYWDK_IMPORT bool               XySysSocketSend(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle, const void* Buffer, UINT32 Length, UINT32 Flags, UINT32* OutBytesSent);
    XYWDK_IMPORT bool               XySysSocketSendTo(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle, const void* Buffer, UINT32 Length, UINT32 Flags, const XYOS_SOCKADDR* DestAddr, UINT32* OutBytesSent);
    XYWDK_IMPORT bool               XySysSocketRecv(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle, void* Buffer, UINT32 MaxLength, UINT32 Flags, UINT32 TimeoutMs, UINT32* OutBytesReceived);
    XYWDK_IMPORT bool               XySysSocketRecvFrom(XYOS_HANDLE Caller, XYOS_SOCKET_HANDLE SocketHandle, void* Buffer, UINT32 MaxLength, UINT32 Flags, XYOS_SOCKADDR* OutSrcAddr, UINT32 TimeoutMs, UINT32* OutBytesReceived);
    XYWDK_IMPORT bool               XySysHttpIsReady(XYOS_HANDLE Caller);
    XYWDK_IMPORT bool               XySysHttpRequest(XYOS_HANDLE Caller, const XYOS_HTTP_REQUEST* Req, XYOS_HTTP_RESPONSE* OutResp);
    XYWDK_IMPORT bool               XySysHttpGet(XYOS_HANDLE Caller, const CHAR8* Url, void* OutBodyBuf, UINT32 MaxBufSize, UINT32* OutBodyLen, UINT32* OutStatusCode);
    XYWDK_IMPORT bool               XySysHttpPostJson(XYOS_HANDLE Caller, const CHAR8* Url, const CHAR8* CustomHeaders, const CHAR8* JsonBody, void* OutRespBuf, UINT32 MaxBufSize, UINT32* OutRespLen, UINT32* OutStatusCode);
    XYWDK_IMPORT bool               XySysHttpDownloadFile(XYOS_HANDLE Caller, const CHAR8* Url, const CHAR8* SaveFsPath, UINT32* OutBytesSaved, UINT32* OutStatusCode);

    /* ---- 分级调试日志、内核定时器与核心拓扑查询 (7 项) ---- */
    XYWDK_IMPORT void               XySysDbgPrintEx(XYOS_HANDLE Caller, UINT32 Level, const char* Format, va_list Args);
    XYWDK_IMPORT UINT32             XySysRegisterTimer(XYOS_HANDLE Caller, XYOS_TIMER_CALLBACK Callback, void* Context, UINT32 PeriodMs, bool IsPeriodic);
    XYWDK_IMPORT bool               XySysCancelTimer(XYOS_HANDLE Caller, UINT32 TimerId);
    XYWDK_IMPORT UINT32             XySysGetCurrentApicId(XYOS_HANDLE Caller);
    XYWDK_IMPORT UINT32             XySysGetTotalCoreCount(XYOS_HANDLE Caller);
    XYWDK_IMPORT UINT32             XySysGetHostCoreCount(XYOS_HANDLE Caller);
    XYWDK_IMPORT UINT32             XySysGetGuestCoreCount(XYOS_HANDLE Caller);

    /* ---- 新增导出：设备归属、受限 Post-Exit、统一 BugCheck 与日志阈值 ---- */
    XYWDK_IMPORT bool               XySysGetDeviceList(XYOS_HANDLE Caller, XYOS_PCI_DEVICE_INFO* Buffer, UINT32 BufferCapacity, UINT32* OutCount);
    XYWDK_IMPORT bool               XySysSetDeviceOwner(XYOS_HANDLE Caller, UINT16 Bus, UINT16 Dev, UINT16 Func, XyDeviceOwner Owner);
    XYWDK_IMPORT XYOS_STATUS        XySysRegisterPostExitCallback(XYOS_HANDLE Caller, XYOS_EBS_CALLBACK Callback, void* Context, UINT32 Altitude);
    XYWDK_IMPORT void               XySysKeBugCheckEx(XYOS_HANDLE Caller, UINT32 Code, UINT32 Flags, UINT64 Param1, UINT64 Param2, UINT64 Param3, UINT64 Param4, const char* Format, va_list Args);
    XYWDK_IMPORT XYOS_STATUS        XySysRegisterBugCheckCallback(XYOS_HANDLE Caller, XYOS_BUGCHECK_CALLBACK Callback, void* Context, UINT32 Altitude);
    XYWDK_IMPORT UINT32             XySysGetKernelLogLevel(XYOS_HANDLE Caller);
}

/* =========================================================================
 * [ 5. 对外包装函数 ]
 * =========================================================================
 *
 * 本节的每个函数都只做一件事：把 `g_XyMyHandle` 塞成第一个实参，
 * 其余参数原样转发。之所以为"转发"单独写一层而不是做成宏：
 *
 * - 宏无法被调试器识别成函数，断点会落在奇怪的地方；
 * - 宏会在调用点的汇编里展开，一旦某个参数求值两次就是灾难；
 * - 这一层是唯一能集中插入审计日志/参数校验的位置（后续扩展点）。
 *
 * 详细的接口契约（参数含义、返回值、危险点）在 `include/xyos_inline.h`
 * 中按 @ref MemoryAPI / @ref TaskAPI / @ref DebugAPI / @ref DeviceAPI /
 * @ref InterruptAPI / @ref PciConfig / @ref VmiCoreAPI 分组给出，
 * 本节只补充"实现侧"的注意事项。
 * ========================================================================= */

/* -------------------------------------------------------------------------
 * 调试日志
 * ---------------------------------------------------------------------- */

/**
 * @brief 转发到内核日志终端
 * @details
 * 这里是唯一需要处理可变参数的地方：包装层用 `va_start` 把调用点的
 * 变参收进一个 `va_list`，再整体传给内核。内核侧用 `va_list` 而不是
 * `...`，是因为在 x64 上可变参数实际是"一个指向栈/寄存器保存区的指针"，
 * 可以被传递但不能被重复遍历。
 *
 * @note `va_end` 必须调用。在 MSVC x64 上它是空操作，但在其他 ABI 下
 *       可能用于释放资源，漏掉属于未定义行为。
 */
extern "C" void XyDbgPrint(const char* Format, ...) {
    va_list args;
    va_start(args, Format);
    XySysDbgPrint(g_XyMyHandle, Format, args);
    va_end(args);
}

/* -------------------------------------------------------------------------
 * 内存管理
 * ---------------------------------------------------------------------- */

/**
 * @brief 转发到内核物理池分配器
 * @note 返回 nullptr 表示池耗尽，调用方必须判空。
 */
extern "C" void* XyAllocatePool(UINT64 Size)
{
    return XySysAllocatePool(g_XyMyHandle, Size);
}

/**
 * @brief 转发到内核物理池释放
 * @warning Double-Free 与指针偏移都会静默破坏池链表，内核无力校验。
 */
extern "C" void XyFreePool(void* Ptr)
{
    XySysFreePool(g_XyMyHandle, Ptr);
}

/**
 * @brief 转发到内核对齐分配器
 * @note `Alignment` 必须是 2 的幂，否则内核返回 nullptr。
 */
extern "C" void* XyAllocateAlignedPool(UINT64 Size, UINT64 Alignment)
{
    return XySysAllocateAlignedPool(g_XyMyHandle, Size, Alignment);
}

/* -------------------------------------------------------------------------
 * 任务调度
 * ---------------------------------------------------------------------- */

/**
 * @brief 转发到调度器阻塞休眠
 * @warning 持有自旋锁或高 IRQL 时调用会死锁。
 */
extern "C" void XySleep(UINT64 Milliseconds)
{
    XySysSleep(g_XyMyHandle, Milliseconds);
}

/**
 * @brief 转发到 TSC 忙等延时
 * @warning 全程占用 CPU，只用于硬件时序要求或高 IRQL 场景。
 */
extern "C" void XyStallExecution(UINT32 Microseconds)
{
    XySysStallExecution(g_XyMyHandle, Microseconds);
}

/**
 * @brief 转发到调度器主动让出时间片
 */
extern "C" void XyYield()
{
    XySysYield(g_XyMyHandle);
}

/**
 * @brief 转发到当前线程 TID 查询
 * @note 极快，可在高 IRQL 下安全调用。
 */
extern "C" UINT64 XyGetCurrentTid()
{
    return XySysGetCurrentTid(g_XyMyHandle);
}

/**
 * @brief 创建线程，绑核参数固定为"不绑核"
 * @details
 * `0xFFFFFFFF` 在内核侧是一个专用哨兵值，含义是"不限定目标核心，
 * 哪个核空闲就调度到哪个核"。这与 `XyAllocateFreeVector` 里传
 * `0xFFFFFFFF` 表示"不限核申请"是同一套约定。
 *
 * 需要精确绑核时请用 @ref XyCreateThreadOnCore。
 */
extern "C" UINT64 XyCreateThread(void (*EntryPoint)(void*), void* ContextParam, UINT32 Priority)
{
    return XySysCreateThread(g_XyMyHandle, EntryPoint, ContextParam, 0xFFFFFFFF, Priority);
}

/**
 * @brief 创建线程并显式指定绑定的物理核心
 * @param AffinedApicId 目标核心 APIC ID；`0xFFFFFFFF` 表示不绑核。
 * @warning 传入不存在的 APIC ID 时线程会被创建但永不调度，且不报错。
 */
extern "C" UINT64 XyCreateThreadOnCore(void (*EntryPoint)(void*), void* ContextParam, UINT32 AffinedApicId, UINT32 Priority)
{
    return XySysCreateThread(g_XyMyHandle, EntryPoint, ContextParam, AffinedApicId, Priority);
}

/**
 * @brief 转发到线程挂起
 * @warning 挂起自己会导致当前线程永久不被调度。
 */
extern "C" void XySuspendThread(UINT64 Tid)
{
    XySysSuspendThread(g_XyMyHandle, Tid);
}

/**
 * @brief 转发到线程唤醒
 * @note 必须与 @ref XySuspendThread 严格配对。
 */
extern "C" void XyResumeThread(UINT64 Tid)
{
    XySysResumeThread(g_XyMyHandle, Tid);
}

/* -------------------------------------------------------------------------
 * 硬件拓扑
 * ---------------------------------------------------------------------- */

/**
 * @brief 转发到设备台账条目数查询
 */
extern "C" UINT32 XyGetDeviceCount()
{
    return XySysGetDeviceCount(g_XyMyHandle);
}

/**
 * @brief 转发到设备画像查询
 * @warning `OutBarBase` 的实际长度无法被内核校验，调用方必须保证至少 6 个 UINT64。
 */
extern "C" bool XyGetDeviceInfo(UINT32 Index, UINT16* Bus, UINT16* Dev, UINT16* Func, UINT16* VendorId, UINT16* DeviceId, UINT8* ClassCode, UINT8* SubClass, UINT8* Owner, UINT64 OutBarBase[6])
{
    return XySysGetDeviceInfo(g_XyMyHandle, Index, Bus, Dev, Func, VendorId, DeviceId, ClassCode, SubClass, Owner, OutBarBase);
}

/* -------------------------------------------------------------------------
 * 中断控制
 * ---------------------------------------------------------------------- */

/**
 * @brief 申请空闲中断向量，不绑定特定核心
 * @return 向量号（32-255）；耗尽返回 0。
 * @warning 返回 0 表示失败，必须用 `== 0` 判断。
 */
extern "C" UINT32 XyAllocateFreeVector()
{
    return XySysAllocateFreeVector(g_XyMyHandle, 0xFFFFFFFF);
}

/**
 * @brief 挂载 ISR，不绑定特定核心
 * @details
 * 显式向后端补上 `TargetApicId = 0xFFFFFFFF`（全局/广播），
 * 而不是让被调用方去读栈垃圾。详见文件头关于 `XySysConnectInterrupt`
 * 的历史事故记录。
 */
extern "C" XYOS_STATUS XyConnectInterrupt(UINT32 Vector, XYOS_ISR_CALLBACK Isr, UINT32 Altitude, UINT64 DeviceId)
{
    return XySysConnectInterrupt(g_XyMyHandle, Vector, Isr, Altitude, DeviceId, 0xFFFFFFFF);
}

/**
 * @brief 挂载 ISR 并指定分发目标核心
 * @param TargetApicId 目标核心 APIC ID；`0xFFFFFFFF` 表示不限定。
 * @warning 目标核心不存在时 ISR 永不触发，且不报错。
 */
extern "C" XYOS_STATUS XyConnectInterruptEx(UINT32 Vector, XYOS_ISR_CALLBACK Isr, UINT32 Altitude, UINT64 DeviceId, UINT32 TargetApicId)
{
    return XySysConnectInterrupt(g_XyMyHandle, Vector, Isr, Altitude, DeviceId, TargetApicId);
}

/**
 * @brief 摘除本模块挂在该向量上的 ISR
 * @warning `DriverUnload` 里必须调用，否则中断会跳进已回收的镜像。
 */
extern "C" void XyDisconnectInterrupt(UINT32 Vector)
{
    XySysDisconnectInterrupt(g_XyMyHandle, Vector);
}

/* -------------------------------------------------------------------------
 * IRQL 与 SEH 基石
 * ---------------------------------------------------------------------- */

/**
 * @brief 提升当前核心 IRQL
 * @return 抬升前的 IRQL，必须原样交给 @ref XyLowerIrql。
 * @warning 只保护当前核心；抬升期间禁止任何阻塞调用。
 */
extern "C" UINT8 XyRaiseIrql(UINT8 newIrql)
{
    return XySysRaiseIrql(g_XyMyHandle, newIrql);
}

/**
 * @brief 恢复 IRQL 到先前快照
 */
extern "C" void XyLowerIrql(UINT8 oldIrql)
{
    XySysLowerIrql(g_XyMyHandle, oldIrql);
}

/**
 * @brief 登记 SEH 安全落点
 * @param ctx 实际类型是 `kernel_exception`，必须位于被保护代码的栈帧上。
 * @return 进入前的 RFLAGS 快照。
 * @note 驱动开发者请用 `kernel_try` 宏，不要直接调用。
 */
extern "C" UINT64 XyEnterCriticalSection(void* ctx)
{
    return XySysEnterCriticalSection(g_XyMyHandle, ctx);
}

/**
 * @brief 注销 SEH 安全落点
 * @param old_rflags @ref XyEnterCriticalSection 的返回值。
 */
extern "C" void XyLeaveCriticalSection(UINT64 old_rflags)
{
    XySysLeaveCriticalSection(g_XyMyHandle, old_rflags);
}

/**
 * @brief 在 SEH 保护下执行 Thunk
 * @warning 异常发生时 `Thunk` 不会返回，控制流直接跳到 `pSafeRip`。
 *          因此被保护区间内严禁使用任何需要析构的 C++ RAII 对象。
 */
extern "C" void XyExecuteGuardedCode(void* Context, void(__cdecl* Thunk)(void*), UINT64* pSafeRip, UINT64* pSafeRsp)
{
    XySysExecuteGuardedCode(g_XyMyHandle, Context, Thunk, pSafeRip, pSafeRsp);
}

/* -------------------------------------------------------------------------
 * DMA 属性与 TLB
 * ---------------------------------------------------------------------- */

/**
 * @brief 把物理区间改为 UC / WC，供 DMA 直通使用
 * @param WriteCombining true 用 WC（高吞吐，读很慢），false 用 UC（强一致，慢）。
 * @warning 必须传物理地址；应在设备启动前完成改造。
 */
extern "C" bool XyMapMemoryAsDma(UINT64 PhysicalAddress, UINT64 Size, bool WriteCombining)
{
    return XySysMapMemoryAsDma(g_XyMyHandle, PhysicalAddress, Size, WriteCombining);
}

/**
 * @brief 撤销 DMA 直通属性，恢复 Write-Back
 * @warning 地址与跨度必须与改造时完全一致。
 */
extern "C" void XyUnmapMemoryAsDma(UINT64 PhysicalAddress, UINT64 Size)
{
    XySysUnmapMemoryAsDma(g_XyMyHandle, PhysicalAddress, Size);
}

/**
 * @brief 全核心 TLB 刷新（走 IPI，阻塞到全部 ACK）
 * @warning 不能在高 IRQL 或关中断状态下调用，否则收不到自己的 IPI 而死锁。
 */
extern "C" void XyFlushTlbAll()
{
    XySysFlushTlbAll(g_XyMyHandle);
}

/**
 * @brief 单核心 TLB 刷新
 * @param TargetApicId 目标核心 APIC ID。
 * @warning 传入不存在的 ID 会永久等待。
 */
extern "C" void XyFlushTlbTarget(UINT32 TargetApicId)
{
    XySysFlushTlbTarget(g_XyMyHandle, TargetApicId);
}

/* -------------------------------------------------------------------------
 * PCIe 配置空间
 * ---------------------------------------------------------------------- */

/**
 * @brief 读 32 位配置寄存器
 * @param Offset 必须 4 字节对齐。
 * @return 无人应答时返回 0xFFFFFFFF。
 */
extern "C" UINT32 XyPciReadConfig32(UINT16 Bus, UINT16 Dev, UINT16 Func, UINT16 Offset)
{
    return XySysReadConfig32(g_XyMyHandle, Bus, Dev, Func, Offset);
}

/**
 * @brief 写 32 位配置寄存器
 * @warning 高危。写之前先读，只改需要的位。
 */
extern "C" void XyPciWriteConfig32(UINT16 Bus, UINT16 Dev, UINT16 Func, UINT16 Offset, UINT32 Value)
{
    XySysWriteConfig32(g_XyMyHandle, Bus, Dev, Func, Offset, Value);
}

/* -------------------------------------------------------------------------
 * VMI 内存漫游（10 个）
 * ---------------------------------------------------------------------- */

/** @brief 按 CR3 读 Guest 虚拟内存 @see XyVmiReadMemory */
extern "C" bool XyVmiReadMemory(UINT64 GuestCr3, UINT64 GuestVa, void* Buffer, UINT64 Size)
{
    return XySysVmiReadMemory(g_XyMyHandle, GuestCr3, GuestVa, Buffer, Size);
}

/** @brief 按 CR3 写 Guest 虚拟内存（高危） @see XyVmiWriteMemory */
extern "C" bool XyVmiWriteMemory(UINT64 GuestCr3, UINT64 GuestVa, const void* Buffer, UINT64 Size)
{
    return XySysVmiWriteMemory(g_XyMyHandle, GuestCr3, GuestVa, Buffer, Size);
}

/** @brief Guest VA -> PA 翻译（含 2MB/1GB 大页） @see XyVmiTranslateVaToPa */
extern "C" UINT64 XyVmiTranslateVaToPa(UINT64 GuestCr3, UINT64 GuestVa)
{
    return XySysVmiTranslateVaToPa(g_XyMyHandle, GuestCr3, GuestVa);
}

/** @brief 读宿主 Windows 内核内存（无需 CR3） @see XyVmiReadGuestKernel */
extern "C" bool XyVmiReadGuestKernel(UINT64 GuestVa, void* Buffer, UINT64 Size)
{
    return XySysVmiReadGuestKernel(g_XyMyHandle, GuestVa, Buffer, Size);
}

/** @brief 写宿主 Windows 内核内存（极高危） @see XyVmiWriteGuestKernel */
extern "C" bool XyVmiWriteGuestKernel(UINT64 GuestVa, const void* Buffer, UINT64 Size)
{
    return XySysVmiWriteGuestKernel(g_XyMyHandle, GuestVa, Buffer, Size);
}

/** @brief 按 PID 取 EPROCESS 基址 @see XyVmiGetEprocessBase */
extern "C" UINT64 XyVmiGetEprocessBase(UINT32 ProcessId)
{
    return XySysVmiGetEprocessBase(g_XyMyHandle, ProcessId);
}

/** @brief 按进程名取 EPROCESS 基址（最多比对 15 字符） @see XyVmiGetEprocessByName */
extern "C" UINT64 XyVmiGetEprocessByName(const char* ProcessName)
{
    return XySysVmiGetEprocessByName(g_XyMyHandle, ProcessName);
}

/** @brief 从 EPROCESS 取物理 CR3 @see XyVmiGetProcessCr3 */
extern "C" UINT64 XyVmiGetProcessCr3(UINT64 EprocessVa)
{
    return XySysVmiGetProcessCr3(g_XyMyHandle, EprocessVa);
}

/** @brief 按进程名取 PID（未命中返回 0，与 Idle 进程歧义） @see XyVmiGetProcessIdByName */
extern "C" UINT32 XyVmiGetProcessIdByName(const char* ProcessName)
{
    return XySysVmiGetProcessIdByName(g_XyMyHandle, ProcessName);
}

/** @brief 按 PID + 模块名取模块加载基址 @see XyVmiGetModuleBaseByName */
extern "C" UINT64 XyVmiGetModuleBaseByName(UINT32 TargetPid, const char* ModuleName)
{
    return XySysVmiGetModuleBaseByName(g_XyMyHandle, TargetPid, ModuleName);
}

/* -------------------------------------------------------------------------
 * 符号链接
 * ---------------------------------------------------------------------- */

/**
 * @brief 创建 Ring-3 可见的设备符号链接
 * @warning 名字冲突时直接失败，不会覆盖。
 */
extern "C" XYOS_STATUS XyCreateSymbolicLink(const char* LinkName, XYOS_DRIVER_OBJECT* DriverObject)
{
    return XySysCreateSymbolicLink(g_XyMyHandle, LinkName, DriverObject);
}

/**
 * @brief 删除设备符号链接
 * @warning `DriverUnload` 里必须调用，否则下次加载创建同名链接会失败。
 */
extern "C" void XyDeleteSymbolicLink(const char* LinkName)
{
    XySysDeleteSymbolicLink(g_XyMyHandle, LinkName);
}
/* -------------------------------------------------------------------------
 * 受控文件子系统 (句柄管理 / 读写 / 共享锁 / 目录操作)
 * ---------------------------------------------------------------------- */

extern "C" bool XyFsIsReady()
{
    return XySysFsIsReady(g_XyMyHandle);
}

extern "C" bool XyFsGetVolumeInfo(XYOS_FS_VOLUME_INFO* OutInfo)
{
    return XySysFsGetVolumeInfo(g_XyMyHandle, OutInfo);
}

extern "C" XYOS_FILE_HANDLE XyOpenFile(const char* Path, UINT32 DesiredAccess, UINT32 ShareMode, UINT32 CreationDisposition)
{
    return XySysFsOpenFile(g_XyMyHandle, Path, DesiredAccess, ShareMode, CreationDisposition);
}

extern "C" bool XyCloseFile(XYOS_FILE_HANDLE FileHandle)
{
    return XySysFsCloseFile(g_XyMyHandle, FileHandle);
}

extern "C" bool XyReadFile(XYOS_FILE_HANDLE FileHandle, void* Buffer, UINT64 BytesToRead, UINT64* OutBytesRead)
{
    return XySysFsReadFileHandle(g_XyMyHandle, FileHandle, Buffer, BytesToRead, OutBytesRead);
}

extern "C" bool XyWriteFile(XYOS_FILE_HANDLE FileHandle, const void* Buffer, UINT64 BytesToWrite, UINT64* OutBytesWritten)
{
    return XySysFsWriteFileHandle(g_XyMyHandle, FileHandle, Buffer, BytesToWrite, OutBytesWritten);
}

extern "C" bool XySeekFile(XYOS_FILE_HANDLE FileHandle, INT64 Offset, UINT32 Origin, UINT64* OutNewOffset)
{
    return XySysFsSeekFileHandle(g_XyMyHandle, FileHandle, Offset, Origin, OutNewOffset);
}

extern "C" bool XyGetFileSizeByHandle(XYOS_FILE_HANDLE FileHandle, UINT64* OutSize)
{
    return XySysFsGetFileSizeHandle(g_XyMyHandle, FileHandle, OutSize);
}

extern "C" bool XyFlushFile(XYOS_FILE_HANDLE FileHandle)
{
    return XySysFsFlushFileHandle(g_XyMyHandle, FileHandle);
}

extern "C" bool XyQueryFileHandleInfo(XYOS_FILE_HANDLE FileHandle, XYOS_FILE_HANDLE_INFO* OutInfo)
{
    return XySysFsQueryFileHandleInfo(g_XyMyHandle, FileHandle, OutInfo);
}

extern "C" bool XyFileExists(const char* Path)
{
    return XySysFsFileExists(g_XyMyHandle, Path);
}

extern "C" bool XyGetFileSize(const char* Path, UINT64* OutSize)
{
    return XySysFsGetFileSize(g_XyMyHandle, Path, OutSize);
}

extern "C" bool XyDeleteFile(const char* Path)
{
    return XySysFsDeleteFile(g_XyMyHandle, Path);
}

extern "C" bool XyRenameFile(const char* OldPath, const char* NewPath)
{
    return XySysFsRenameFile(g_XyMyHandle, OldPath, NewPath);
}

extern "C" bool XyCreateDirectory(const char* DirPath)
{
    return XySysFsCreateDirectory(g_XyMyHandle, DirPath);
}

extern "C" bool XyDeleteDirectory(const char* DirPath)
{
    return XySysFsDeleteDirectory(g_XyMyHandle, DirPath);
}

extern "C" bool XyListDirectory(const char* DirPath, XYOS_FS_DIR_ENTRY* OutEntries, UINT32 MaxEntries, UINT32* OutCount)
{
    return XySysFsListDirectory(g_XyMyHandle, DirPath, OutEntries, MaxEntries, OutCount);
}

extern "C" bool XyFsFlush()
{
    return XySysFsFlush(g_XyMyHandle);
}

/* -------------------------------------------------------------------------
 * 双阶段统一 INI 配置文件读写 (兼容 UEFI 与 XyOS 运行期)
 * ---------------------------------------------------------------------- */

extern "C" int XyIniGetStr(const char* Section, const char* Key, const char* DefValue, char* Buffer, int BufferSize, const char* Filename)
{
    return XySysIniGetStr(g_XyMyHandle, Section, Key, DefValue, Buffer, BufferSize, Filename);
}

extern "C" long XyIniGetInt(const char* Section, const char* Key, long DefValue, const char* Filename)
{
    return XySysIniGetInt(g_XyMyHandle, Section, Key, DefValue, Filename);
}

extern "C" int XyIniGetBool(const char* Section, const char* Key, int DefValue, const char* Filename)
{
    return XySysIniGetBool(g_XyMyHandle, Section, Key, DefValue, Filename);
}

extern "C" bool XyIniPutStr(const char* Section, const char* Key, const char* Value, const char* Filename)
{
    return XySysIniPutStr(g_XyMyHandle, Section, Key, Value, Filename);
}

extern "C" bool XyIniPutInt(const char* Section, const char* Key, long Value, const char* Filename)
{
    return XySysIniPutInt(g_XyMyHandle, Section, Key, Value, Filename);
}

extern "C" bool XyIniPutBool(const char* Section, const char* Key, int Value, const char* Filename)
{
    return XySysIniPutBool(g_XyMyHandle, Section, Key, Value, Filename);
}

extern "C" bool XyIniHasKey(const char* Section, const char* Key, const char* Filename)
{
    return XySysIniHasKey(g_XyMyHandle, Section, Key, Filename);
}

/* -------------------------------------------------------------------------
 * 裸机 xHCI 状态查询与非系统盘 USB 外设传输
 * ---------------------------------------------------------------------- */

extern "C" bool XyXhciIsControllerReady()
{
    return XySysXhciIsControllerReady(g_XyMyHandle);
}

extern "C" bool XyXhciGetControllerInfo(XYOS_XHCI_CONTROLLER_INFO* OutInfo)
{
    return XySysXhciGetControllerInfo(g_XyMyHandle, OutInfo);
}

extern "C" UINT32 XyXhciGetUsbDeviceCount()
{
    return XySysXhciGetUsbDeviceCount(g_XyMyHandle);
}

extern "C" bool XyXhciGetUsbDeviceInfo(UINT32 Index, XYOS_USB_DEVICE_INFO* OutInfo)
{
    return XySysXhciGetUsbDeviceInfo(g_XyMyHandle, Index, OutInfo);
}

extern "C" bool XyXhciIsMassStorageReady()
{
    return XySysXhciIsMassStorageReady(g_XyMyHandle);
}

extern "C" bool XyXhciGetStorageInfo(XYOS_XHCI_STORAGE_INFO* OutInfo)
{
    return XySysXhciGetStorageInfo(g_XyMyHandle, OutInfo);
}

extern "C" bool XyXhciControlTransfer(UINT8 SlotId, UINT8 BmRequestType, UINT8 BRequest, UINT16 WValue, UINT16 WIndex, void* DataBuffer, UINT16 DataLength, bool DirectionIn)
{
    return XySysXhciControlTransfer(g_XyMyHandle, SlotId, BmRequestType, BRequest, WValue, WIndex, DataBuffer, DataLength, DirectionIn);
}

extern "C" bool XyXhciBulkTransfer(UINT8 SlotId, bool DirectionIn, void* DataBuffer, UINT32 TransferLength, UINT32 TimeoutMs)
{
    return XySysXhciBulkTransfer(g_XyMyHandle, SlotId, DirectionIn, DataBuffer, TransferLength, TimeoutMs);
}

/* -------------------------------------------------------------------------
 * 内核网络协议栈 (Wi-Fi 6 动态扫描/配置持久化 + IPv4/IPv6 + TCP/UDP/ICMP) 与事件驱动受控 Socket 通信 (22 项)
 * ---------------------------------------------------------------------- */

extern "C" bool XyNetIsReady()
{
    return XySysNetIsReady(g_XyMyHandle);
}

extern "C" bool XyNetGetStatus(XYOS_NET_STATUS_INFO* OutStatus)
{
    return XySysNetGetStatus(g_XyMyHandle, OutStatus);
}

extern "C" bool XyNetGetConnectivityState(UINT32* OutConnectivityFlags)
{
    return XySysNetGetConnectivityState(g_XyMyHandle, OutConnectivityFlags);
}

extern "C" bool XyWifiScan(XYOS_WIFI_AP_INFO* OutApList, UINT32 MaxCount, UINT32* OutCount)
{
    return XySysNetScanWifi(g_XyMyHandle, OutApList, MaxCount, OutCount);
}

extern "C" bool XyWifiConnectEx(const char* Ssid, const char* KeyPassphrase, bool SaveProfileOnSuccess, UINT32 TimeoutMs)
{
    return XySysNetConnectWifiEx(g_XyMyHandle, Ssid, KeyPassphrase, SaveProfileOnSuccess, TimeoutMs);
}

extern "C" bool XyNetConnectWifi(const char* Ssid, const char* KeyPassphrase)
{
    return XySysNetConnectWifi(g_XyMyHandle, Ssid, KeyPassphrase);
}

extern "C" bool XyNetDisconnectWifi()
{
    return XySysNetDisconnectWifi(g_XyMyHandle);
}

extern "C" bool XyWifiDeleteProfile(const char* Ssid)
{
    return XySysNetDeleteWifiProfile(g_XyMyHandle, Ssid);
}

extern "C" bool XyNetConfigureIpv4(UINT32 LocalIp, UINT32 Netmask, UINT32 Gateway, UINT32 Dns, bool UseDhcp)
{
    return XySysNetConfigureIpv4(g_XyMyHandle, LocalIp, Netmask, Gateway, Dns, UseDhcp);
}

extern "C" bool XyNetPingIpv4(UINT32 TargetIp, UINT32 TimeoutMs, UINT32* OutRttUs)
{
    return XySysNetPingIpv4(g_XyMyHandle, TargetIp, TimeoutMs, OutRttUs);
}

extern "C" bool XyNetPollRx(UINT32 MaxPackets)
{
    return XySysNetPollRx(g_XyMyHandle, MaxPackets);
}

extern "C" XYOS_SOCKET_HANDLE XySocketCreate(UINT32 Domain, UINT32 Type, UINT32 Protocol)
{
    return XySysSocketCreate(g_XyMyHandle, Domain, Type, Protocol);
}

extern "C" bool XySocketClose(XYOS_SOCKET_HANDLE SocketHandle)
{
    return XySysSocketClose(g_XyMyHandle, SocketHandle);
}

extern "C" bool XySocketBind(XYOS_SOCKET_HANDLE SocketHandle, const XYOS_SOCKADDR* LocalAddr)
{
    return XySysSocketBind(g_XyMyHandle, SocketHandle, LocalAddr);
}

extern "C" bool XySocketConnect(XYOS_SOCKET_HANDLE SocketHandle, const XYOS_SOCKADDR* RemoteAddr, UINT32 TimeoutMs)
{
    return XySysSocketConnect(g_XyMyHandle, SocketHandle, RemoteAddr, TimeoutMs);
}

extern "C" bool XySocketListen(XYOS_SOCKET_HANDLE SocketHandle, UINT32 Backlog)
{
    return XySysSocketListen(g_XyMyHandle, SocketHandle, Backlog);
}

extern "C" XYOS_SOCKET_HANDLE XySocketAccept(XYOS_SOCKET_HANDLE ListenSocket, XYOS_SOCKADDR* OutPeerAddr, UINT32 TimeoutMs)
{
    return XySysSocketAccept(g_XyMyHandle, ListenSocket, OutPeerAddr, TimeoutMs);
}

extern "C" bool XySocketRegisterCallback(XYOS_SOCKET_HANDLE SocketHandle, XYOS_SOCKET_CALLBACK Callback, void* UserContext)
{
    return XySysSocketRegisterCallback(g_XyMyHandle, SocketHandle, Callback, UserContext);
}

extern "C" bool XySocketSend(XYOS_SOCKET_HANDLE SocketHandle, const void* Buffer, UINT32 Length, UINT32 Flags, UINT32* OutBytesSent)
{
    return XySysSocketSend(g_XyMyHandle, SocketHandle, Buffer, Length, Flags, OutBytesSent);
}

extern "C" bool XySocketSendTo(XYOS_SOCKET_HANDLE SocketHandle, const void* Buffer, UINT32 Length, UINT32 Flags, const XYOS_SOCKADDR* DestAddr, UINT32* OutBytesSent)
{
    return XySysSocketSendTo(g_XyMyHandle, SocketHandle, Buffer, Length, Flags, DestAddr, OutBytesSent);
}

extern "C" bool XySocketRecv(XYOS_SOCKET_HANDLE SocketHandle, void* Buffer, UINT32 MaxLength, UINT32 Flags, UINT32 TimeoutMs, UINT32* OutBytesReceived)
{
    return XySysSocketRecv(g_XyMyHandle, SocketHandle, Buffer, MaxLength, Flags, TimeoutMs, OutBytesReceived);
}

extern "C" bool XySocketRecvFrom(XYOS_SOCKET_HANDLE SocketHandle, void* Buffer, UINT32 MaxLength, UINT32 Flags, XYOS_SOCKADDR* OutSrcAddr, UINT32 TimeoutMs, UINT32* OutBytesReceived)
{
    return XySysSocketRecvFrom(g_XyMyHandle, SocketHandle, Buffer, MaxLength, Flags, OutSrcAddr, TimeoutMs, OutBytesReceived);
}

extern "C" bool XyHttpIsReady()
{
    return XySysHttpIsReady(g_XyMyHandle);
}

extern "C" bool XyHttpRequest(const XYOS_HTTP_REQUEST* Req, XYOS_HTTP_RESPONSE* OutResp)
{
    return XySysHttpRequest(g_XyMyHandle, Req, OutResp);
}

extern "C" bool XyHttpGet(const CHAR8* Url, void* OutBodyBuf, UINT32 MaxBufSize, UINT32* OutBodyLen, UINT32* OutStatusCode)
{
    return XySysHttpGet(g_XyMyHandle, Url, OutBodyBuf, MaxBufSize, OutBodyLen, OutStatusCode);
}

extern "C" bool XyHttpPostJson(const CHAR8* Url, const CHAR8* CustomHeaders, const CHAR8* JsonBody, void* OutRespBuf, UINT32 MaxBufSize, UINT32* OutRespLen, UINT32* OutStatusCode)
{
    return XySysHttpPostJson(g_XyMyHandle, Url, CustomHeaders, JsonBody, OutRespBuf, MaxBufSize, OutRespLen, OutStatusCode);
}

extern "C" bool XyHttpDownloadFile(const CHAR8* Url, const CHAR8* SaveFsPath, UINT32* OutBytesSaved, UINT32* OutStatusCode)
{
    return XySysHttpDownloadFile(g_XyMyHandle, Url, SaveFsPath, OutBytesSaved, OutStatusCode);
}

/* -------------------------------------------------------------------------
 * 分级调试日志、内核定时器与核心拓扑查询 (7 项)
 * ---------------------------------------------------------------------- */

extern "C" void XyDbgPrintEx(UINT32 Level, const char* Format, ...)
{
    va_list args;
    va_start(args, Format);
    XySysDbgPrintEx(g_XyMyHandle, Level, Format, args);
    va_end(args);
}

extern "C" UINT32 XyRegisterTimer(XYOS_TIMER_CALLBACK Callback, void* Context, UINT32 PeriodMs, bool IsPeriodic)
{
    return XySysRegisterTimer(g_XyMyHandle, Callback, Context, PeriodMs, IsPeriodic);
}

extern "C" bool XyCancelTimer(UINT32 TimerId)
{
    return XySysCancelTimer(g_XyMyHandle, TimerId);
}

extern "C" UINT32 XyGetCurrentApicId()
{
    return XySysGetCurrentApicId(g_XyMyHandle);
}

extern "C" UINT32 XyGetTotalCoreCount()
{
    return XySysGetTotalCoreCount(g_XyMyHandle);
}

extern "C" UINT32 XyGetHostCoreCount()
{
    return XySysGetHostCoreCount(g_XyMyHandle);
}

extern "C" UINT32 XyGetGuestCoreCount()
{
    return XySysGetGuestCoreCount(g_XyMyHandle);
}


extern "C" bool XyGetDeviceList(XYOS_PCI_DEVICE_INFO* Buffer, UINT32 BufferCapacity, UINT32* OutCount)
{
    return XySysGetDeviceList(g_XyMyHandle, Buffer, BufferCapacity, OutCount);
}

extern "C" bool XySetDeviceOwner(UINT16 Bus, UINT16 Dev, UINT16 Func, XyDeviceOwner Owner)
{
    return XySysSetDeviceOwner(g_XyMyHandle, Bus, Dev, Func, Owner);
}

extern "C" XYOS_STATUS XyRegisterPostExitCallback(XYOS_EBS_CALLBACK Callback, void* Context, UINT32 Altitude)
{
    return XySysRegisterPostExitCallback(g_XyMyHandle, Callback, Context, Altitude);
}

extern "C" void XyKeBugCheck(UINT32 Code, const char* Format, ...)
{
    va_list args;
    va_start(args, Format);
    XySysKeBugCheckEx(g_XyMyHandle, Code, 0U, 0ULL, 0ULL, 0ULL, 0ULL, Format, args);
    va_end(args);
}

extern "C" void XyKeBugCheckEx(UINT32 Code, UINT64 Param1, UINT64 Param2, UINT64 Param3, UINT64 Param4, const char* Format, ...)
{
    va_list args;
    va_start(args, Format);
    XySysKeBugCheckEx(g_XyMyHandle, Code, XYOS_BUGCHECK_FLAG_EX, Param1, Param2, Param3, Param4, Format, args);
    va_end(args);
}

extern "C" XYOS_STATUS XyRegisterBugCheckCallback(XYOS_BUGCHECK_CALLBACK Callback, void* Context, UINT32 Altitude)
{
    return XySysRegisterBugCheckCallback(g_XyMyHandle, Callback, Context, Altitude);
}

extern "C" UINT32 XyGetKernelLogLevel()
{
    return XySysGetKernelLogLevel(g_XyMyHandle);
}
// ============================================================================
// 【总线兼容符号】bstd 运行时（libC++_Runtime.a）会引用这两个符号。
// 按设计它们由 XyOS 加载器在模块被拉起时注入；SDK 侧必须给出定义，
// 否则第三方驱动链接 bstd:: 容器时会报 undefined reference。
// 若当前 XyOS 版本尚未注入，保持为空指针，容器请优先使用 XyAllocatePool。
// ============================================================================
extern "C" {
    void*              g_SysBus         = nullptr;
    unsigned long long g_MyModuleHandle = 0;
}
