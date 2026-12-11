/**
 * @file xyos_inline.h
 * @brief XyWdk 面向第三方驱动的公有 API 声明层（Ring-0）
 *
 * @details
 * ============================================================================
 * 【本文件在整条调用链上的位置】
 * ============================================================================
 *
 * XyOS 的驱动调用一条内核能力，物理上要穿过 5 层：
 *
 * @verbatim
 *   第 1 层  驱动源码        XyCreateThread(Entry, Ctx, Prio);
 *              |
 *              v
 *   第 2 层  XyWdk.lib        xyddk.cpp 里的同名包装函数（本文件声明它们）
 *              |              职责：偷偷把 g_XyMyHandle 塞成第 1 个实参
 *              v
 *   第 3 层  XyOSCore.lib     Xyddk.def 生成的导入库（只有符号名，没有代码）
 *              |              职责：让链接器闭嘴，把调用点留成一个 IAT 槽
 *              v
 *   第 4 层  LdrMgr           加载驱动 PE 时按【名字】填 IAT
 *              |              职责：查 g_ApiExportMap 白名单，未命中直接拒载
 *              v
 *   第 5 层  xyoskrnl         proxy_core.cpp 里的 Proxy_* 函数
 *                             职责：校验 Caller 身份 / 权限，再转调真正的子系统
 * @endverbatim
 *
 * 【为什么第 5 层的 Caller 参数被藏起来，不让开发者填】
 *   `Caller` 是一个内核签发、不可伪造的身份凭证。内核的每一个 `Proxy_*`
 *   入口做的第一件事就是拿这个句柄去反查模块权限等级（XY_PRIV_*），
 *   决定是否放行。如果让驱动自己填，驱动只要填内核自己的句柄，就瞬间
 *   拿到了 XY_PRIV_GOD —— 整套权限体系原地失效。
 *   因此本层所有函数签名里【故意不出现】XYOS_HANDLE，它由第 2 层注入，
 *   它的值来自第 4 层加载器在调用 GsXyDriverEntry 时下发的
 *   `DriverObject->DriverHandle`，整条链上不存在任何一处可以由驱动自己
 *   指定的位置。这就是"身份不可伪造"原则的落地方式。
 *
 * 【为什么本文件不 include 任何标准头】
 *   驱动的编译单元里同时存在 XyOS 的定宽整型（UINT8/UINT16/UINT32/UINT64）
 *   与可能的 <stdint.h>。XyOS 刻意不使用 <stdint.h>，因为裸机环境下
 *   `uint32_t` 的实际宽度由编译器决定，而内核与驱动之间只承认"物理上就是
 *   4 字节"。所有宽度都是 `unsigned __int32` 这类编译器内建类型硬编码出来的，
 *   详见 `xyos_def.h` 的说明。
 *
 * @note 开发者【必须】通过 `#include "xyddk.h"` 间接引入本文件。
 *       单独 include 本文件会缺少 `xyos_seh.h` 提供的宏，导致
 *       `kernel_try` 不可用（虽然能编译通过，但运行时没有异常保护）。
 *
 * @copyright Copyright (c) XyOS Core Team. All rights reserved.
 * @version 1.0.0 (VMI Memory Engine Edition)
 */

#pragma once

#include "xyos_def.h"
#include "xyos_arch.h"

#ifdef __cplusplus
extern "C" {
#endif

    /* ========================================================================
     * [ 板块 1 ] 物理内存池
     * ====================================================================== */

    /**
     * @defgroup MemoryAPI 内核级物理内存池
     * @brief 驱动申请 / 归还物理连续内存的唯一合法通道
     * @details
     * 【为什么驱动不能自己 malloc】
     *   在裸机环境里，"堆"这个概念根本不存在 —— 没有操作系统替你管理
     *   进程地址空间，也没有 `malloc` 背后的 brk/mmap 系统调用。
     *   XyOS 在启动早期把所有可用 RAM 收编成自己的物理池，因此驱动想拿
     *   内存，只能向池主申请。
     *
     * 【为什么返回值是裸指针而不是句柄】
     *   内核返回的地址是驱动当前页表中的虚拟地址，归属驱动自己的地址空间。
     *   驱动拿到的指针是真实可解引用的，不需要像 Windows 那样再做一次
     *   `MmMapLockedPages`。代价是这份内存在驱动卸载前必须自己还回去，
     *   内核不会替驱动做垃圾回收。
     * @{
     */

     /**
      * @brief 从微内核全局物理池申请一块【物理连续】的内存
      *
      * @details
      * 这里的 "Pool" 与 Windows 的 `ExAllocatePool` 语义接近，但有一个
      * 关键差异：XyOS 的池保证返回的内存物理连续。因为 XyOS 运行在
      * 关闭分页或者恒等映射的早期阶段，硬件 DMA 引擎看到的就是物理地址。
      *
      * 如果只是普通的缓冲区（例如字符串、临时计算数组），用这个接口即可。
      * 如果这块内存要交给硬件 DMA 引擎（网卡描述符环、NVMe 队列），
      * 除了物理连续之外通常还要求地址对齐，请改用
      * @ref XyAllocateAlignedPool 。
      *
      * @param[in] Size 需要分配的字节数。传 0 属于未定义行为，内核可能
      *                 返回一个非空的小块，调用方不要依赖它。
      *
      * @return void* 成功返回可直接解引用的虚拟地址；池耗尽或参数非法返回 nullptr。
      *
      * @warning 返回 nullptr 是【正常】的资源耗尽信号，不是异常。
      *          每一次调用都必须判空，裸机环境下空指针解引用会直接
      *          触发 #PF，而当时可能还没有装好异常处理。
      *
      * @see XyAllocateAlignedPool, XyFreePool
      */
    void* XyAllocatePool(UINT64 Size);

    /**
     * @brief 把内存归还给微内核物理池
     *
     * @details
     * 内核在这里做的是"标记可重用"，而不是立刻把页面清零。因此归还之后
     * 再去读那块内存，得到的是上一次的残留数据 —— 这既是性能考量，
     * 也意味着驱动必须自己负责在归还前擦除敏感内容。
     *
     * @param[in] Ptr 必须是 @ref XyAllocatePool 或 @ref XyAllocateAlignedPool
     *                返回过的原始指针。
     *
     * @warning 以下三种情况都会破坏内核池的内部链表，且【不会立刻崩溃】，
     *          而是在几十分钟后某个无关模块分配内存时才炸，极难定位：
     *          - 对同一个指针调用两次（Double-Free）
     *          - 传入指针算术偏移后的中间地址（`XyFreePool(p + 16)`）
     *          - 传入栈地址或静态数组地址
     *          内核没有能力校验这三种错误，因为校验本身就要遍历整张池表。
     *
     * @warning 驱动被卸载时，内核不会自动回收它泄漏的内存。长时间
     *          反复加载卸载驱动会耗尽池，症状是后续分配全部返回 nullptr，
     *          而在那之前驱动会一直"看起来正常"。
     *
     * @see XyAllocatePool
     */
    void  XyFreePool(void* Ptr);

    /**
     * @brief 申请一块满足物理地址对齐约束的连续内存
     *
     * @details
     * 【为什么硬件驱动必须用这个而不是 XyAllocatePool】
     *   几乎所有 DMA 硬件都要求描述符环、命令队列的首地址对齐到某个粒度：
     *   - NVMe 的 Admin/IO Submission Queue：必须 4096 字节（页）对齐
     *   - xHCI 的 Device Context Base Address Array：必须 64 字节对齐
     *   - 传统 IDE 的 PRDT：必须 2 字节对齐
     *   如果驱动拿到一个不对齐的地址直接塞给硬件，硬件不会报错，
     *   而是静默地读错描述符内容 —— 表现为"传输偶尔丢数据"，属于最难查的一类 bug。
     *
     * 【为什么参数是自己传 Alignment 而不是内核猜】
     *   内核不知道这块内存要被谁用。对齐要求来自具体硬件的规范书，
     *   只有驱动作者知道。所以内核把决定权交给调用方。
     *
     * @param[in] Size      需要分配的字节数。
     * @param[in] Alignment 对齐粒度，单位字节，【必须是 2 的幂】（1/2/4/8/…/4096/…）。
     *
     * @return void* 成功返回满足对齐要求的地址；参数非法（如 Alignment 不是
     *               2 的幂）或池不足返回 nullptr。
     *
     * @note Alignment 传 1 表示不作对齐要求，等价于 @ref XyAllocatePool 。
     * @note 内核实现上通常会多分配一些，再把首地址向上取整到对齐边界，
     *       多余的部分在头部保留用于 Free 时回退。这意味着实际消耗
     *       物理内存略大于 Size，写资源预算时要把这部分算进去。
     *
     * @see XyAllocatePool, XyFreePool
     */
    void* XyAllocateAlignedPool(UINT64 Size, UINT64 Alignment);

    /** @} */


    /* ========================================================================
     * [ 板块 2 ] 任务调度
     * ====================================================================== */

    /**
     * @defgroup TaskAPI 线程生命周期与时序控制
     * @brief 驱动的多线程模型、延时、以及 CPU 时间片的显式让出
     * @details
     * 【为什么驱动需要自己创建线程】
     *   驱动的 `DriverEntry` 运行在加载器的上下文里，一旦返回，加载器会
     *   立刻去检查 `DriverUnload` 然后收工。任何"长期驻留"的工作
     *   （轮询硬件状态、定时上报、后台处理 IOCTL 队列）都必须搬到
     *   一个独立线程上，否则 DriverEntry 里死等会让整个加载流程卡死。
     *
     * 【本组接口的共同前提】
     *   全部都是"可阻塞"接口，也就是调用后当前线程可能被换下 CPU。
     *   因此绝对不能在持有自旋锁、或者已经提升过 IRQL 的状态下调用，
     *   详见每个函数的 @warning。
     * @{
     */

    /**
     * @brief 在微内核调度器中创建一个全新的执行流
     *
     * @details
     * 创建出来的线程归属于当前驱动模块。内核记录了这个归属关系，
     * 因此当驱动被卸载时，内核可以凭它找到并终止这些残留线程 ——
     * 但这只是兜底，驱动仍应在 `DriverUnload` 里主动收尾。
     *
     * 【为什么没有"让用户传 Caller/Affinity"】
     *   Caller 由 SDk 注入（见文件头）。
     *   绑核参数固定为 0xFFFFFFFF（不绑核），由调度器自行决定跑在哪个
     *   物理核心上。这个默认值对大多数驱动是合理的：绑死单核会让驱动
     *   在高负载时饿死。如果确实需要绑核（例如该线程只处理某个
     *   特定 APIC 上的设备中断后半部），请使用 @ref XyCreateThreadOnCore 。
     *
     * @param[in] EntryPoint   线程主函数。签名固定为 `void f(void* Context)`，
     *                         返回即代表线程退出。函数返回后这份栈会被回收，
     *                         不要在里面再访问栈上的局部变量地址。
     * @param[in] ContextParam 原样透传给 EntryPoint 的不透明指针，可为 nullptr。
     *                         若指向堆内存，生命周期由驱动自己保证。
     * @param[in] Priority     初始优先级，取值见 `XYOS_THREAD_PRIORITY_*` 宏。
     *                         传越界值会被内核夹取到合法区间，但不要依赖这个行为。
     *
     * @return UINT64 成功返回该线程的全局唯一 TID（非 0）；失败返回 0。
     *                TID 0 被保留给 Idle 线程，因此 0 一定代表失败。
     *
     * @warning 新线程可能在函数返回前就已经开始执行，甚至已经跑完。
     *          不要在调用之后才去初始化新线程要用的共享数据 —— 竞态已经发生。
     *
     * @note 线程会立即进入就绪队列，创建即运行，没有 Windows 那种
     *       "Create 之后还要 Resume" 的两段式。
     *
     * @see XyCreateThreadOnCore, XySuspendThread, XyResumeThread
     */
    UINT64 XyCreateThread(void (*EntryPoint)(void*), void* ContextParam, UINT32 Priority);

    /**
     * @brief 创建线程并把它绑定到指定的物理核心上
     *
     * @details
     * 与 @ref XyCreateThread 的唯一差别是 `AffinedApicId` 由调用方指定。
     *
     * 【什么时候真的需要绑核】
     *   典型场景是把"处理某个硬件设备中断后半部"的线程绑到同一个
     *   物理核心上：该设备的中断只路由到这一个核，线程也就跟着跑在这个核，
     *   线程与中断共享同一份 L1/L2 cache，省掉跨核缓存同步的开销。
     *   反过来，绑核会让调度器失去灵活性 —— 该核被别的线程占满时，
     *   这个线程只能干等，不能迁移。非必要不要绑。
     *
     * @param[in] EntryPoint    线程主函数，签名 `void f(void* Context)`。
     * @param[in] ContextParam  透传指针，可为 nullptr。
     * @param[in] AffinedApicId 目标物理核心的 APIC ID。传 0xFFFFFFFF 表示不绑核，
     *                          行为与 @ref XyCreateThread 完全一致。
     * @param[in] Priority      初始优先级。
     *
     * @return UINT64 成功返回 TID；失败返回 0。
     *
     * @warning 传入一个不存在的 APIC ID 时，线程会被创建但永远不会被调度，
     *          表现为"创建成功但线程不跑"。APIC ID 的合法列表请先用
     *          @ref XyGetDeviceCount 之外的拓扑接口确认，或直接传 0xFFFFFFFF。
     *
     * @see XyCreateThread
     */
    UINT64 XyCreateThreadOnCore(void (*EntryPoint)(void*), void* ContextParam, UINT32 AffinedApicId, UINT32 Priority);

    /**
     * @brief 让当前线程阻塞指定毫秒数并让出 CPU
     *
     * @details
     * 这是"礼貌的"延时：线程被移出就绪队列并挂上定时器，CPU 会去跑
     * 别的线程。对比 @ref XyStallExecution 的"死等"，这里 CPU 时间是
     * 真正被交出去的。
     *
     * 【为什么参数是 UINT64 毫秒而不是 CPU tick】
     *   驱动的作者关心的是"等 100 毫秒"，不是"等多少个 TSC 周期"。
     *   内核内部会把毫秒换算成自己的 tick，换算用的频率来自
     *   `XYOS_SHARED_DATA` 里的 TSC 频率，因此不会因为 CPU 变频而漂移。
     *
     * @param[in] Milliseconds 休眠毫秒数。传 0 等价于 @ref XyYield 。
     *
     * @note 实际休眠时间可能长于请求值（调度延迟、被更高优先级线程抢占），
     *       但不会短于请求值。不要把 Sleep 当精确计时器用。
     *
     * @warning 【绝对禁止】在持有自旋锁、或已通过 @ref XyRaiseIrql 提升
     *          IRQL、或处于 `kernel_try` 保护区内部时调用。此时调度器
     *          无法安全换栈，直接触发内核断言或死锁。
     *
     * @see XyStallExecution, XyYield
     */
    void   XySleep(UINT64 Milliseconds);

    /**
     * @brief 微秒级硬自旋延时，期间【不会】让出 CPU
     *
     * @details
     * 内核直接轮询 TSC 寄存器直到时间到，全程占用 CPU，不进入调度。
     *
     * 【为什么已经有了 Sleep 还需要这个东西】
     *   有一类等待是调度器无法介入的：
     *   - 硬件规范要求两个寄存器写之间必须间隔至少 N 微秒（USB 端口复位、
     *     PCIe 链路训练状态轮询），此时如果被换下 CPU，间隔会变成毫秒级，
     *     硬件状态机直接超时。
     *   - 当前处于高 IRQL，调度器根本不允许换线程。
     *   - 已经关了中断，任何会调度出去的操作都会死锁。
     *   这三种场合只能用死等。
     *
     * @param[in] Microseconds 需要死等的微秒数。传 0 立即返回。
     *
     * @warning 这是纯粹的 CPU 空转。在 100 微秒的量级上无所谓，
     *          但如果在热路径上死等几毫秒，整机响应都会肉眼可见地变卡。
     *          能用 @ref XySleep 的地方一律不要用这个。
     *
     * @warning 死等期间中断【仍然是开着的】（除非你另外关了），
     *          因此 ISR 依然可能在等待中途插进来。
     *
     * @see XySleep
     */
    void   XyStallExecution(UINT32 Microseconds);

    /**
     * @brief 主动交出当前线程剩余的 CPU 时间片
     *
     * @details
     * 线程仍然处于就绪状态（不是阻塞），只是排到同优先级队列的队尾，
     * 把 CPU 让给下一个。如果没有其他就绪线程，调用会立刻返回，
     * 相当于什么也没做。
     *
     * 【典型用途：无锁退避】
     * @code
     * while (InterlockedCompareExchange(&flag, 1, 0) != 0) {
     *     XyYield();          // 别把整个核空转烧掉
     * }
     * @endcode
     * 在单核系统里，如果自旋方不让出，持锁方永远拿不到 CPU，
     * 形成活锁。Yield 是打破这种局面的最小代价手段。
     *
     * @warning 与 @ref XySleep 相同的限制：不能在持有自旋锁或高 IRQL
     *          状态下调用。
     */
    void   XyYield();

    /**
     * @brief 查询"正在执行这行代码"的线程的 TID
     *
     * @details
     * 注意语义：返回的不是"当前线程对象"，而是"此刻占用这个 CPU 的那个线程"。
     * 同一次调用在不同时刻返回不同值是完全正常的，因为线程会被换下 CPU。
     *
     * 【为什么驱动需要知道自己的 TID】
     *   - 把它记下来，之后可以传给别人用于 @ref XySuspendThread /
     *     @ref XyResumeThread 定向控制。
     *   - 打日志时带上 TID，多线程交错输出才能理清因果顺序。
     *
     * @return UINT64 当前线程的全局唯一 TID，一定是非 0 值。
     *
     * @note 这个调用本身极快（只是读一个每 CPU 变量），可以在
     *       高 IRQL 下安全调用，不受其他 TaskAPI 的限制。
     */
    UINT64 XyGetCurrentTid();

    /**
     * @brief 冻结目标线程，把它移出就绪队列
     *
     * @details
     * 线程被挂起后不再获得任何 CPU 时间，但它的栈、上下文、TID 全部保留。
     * 直到有人调用 @ref XyResumeThread 才恢复。
     *
     * 【为什么需要这个而不是直接杀掉线程】
     *   挂起是可逆的，线程恢复后从它被挂起的那条指令继续往下走，
     *   所有局部变量、栈帧都还在。这使得"临时冻结一个正在做危险操作的
     *   后台线程，让当前上下文先完成独占访问，再解冻"成为可能。
     *   如果直接终止，线程正在持有的资源就永远没人释放了。
     *
     * @param[in] Tid 目标线程的 TID。传 0 或传入已退出的 TID 会被内核
     *                忽略（不报错也不做事）。
     *
     * @note 挂起是异步的：函数返回时目标线程可能还在跑最后几条指令。
     *       如果必须确保它已经停下来，请在调用后自己加同步。
     *
     * @warning 挂起自己会导致当前线程永远不再被调度（自己没法
     *          调用 Resume 来救自己）。内核不阻止这种行为。
     *
     * @see XyResumeThread
     */
    void XySuspendThread(UINT64 Tid);

    /**
     * @brief 解冻被挂起的线程，让它重新回到就绪队列
     *
     * @details
     * 与 @ref XySuspendThread 严格配对。线程从被挂起时的指令边界继续执行。
     *
     * @param[in] Tid 目标线程的 TID。对一个并未挂起的线程调用是无害的
     *                （内核内部有挂起计数，多余的 Resume 会被忽略）。
     *
     * @note 每一次 Suspend 都必须有一次对应的 Resume。挂起计数不平衡
     *       会让线程永久冻死，且没有任何诊断信息。
     *
     * @see XySuspendThread
     */
    void XyResumeThread(UINT64 Tid);

    /** @} */


    /* ========================================================================
     * [ 板块 3 ] 调试日志
     * ====================================================================== */

    /**
     * @defgroup DebugAPI 系统级日志终端
     * @brief 把驱动内部状态汇入微内核日志系统
     * @details
     * 【为什么驱动不能直接用 printf】
     *   裸机环境下没有 `stdout` 这个文件描述符。XyOS 的日志最终流向
     *   两个地方：串口（COM1，供宿主机抓取）和屏幕帧缓冲。
     *   `XyDbgPrint` 就是唯一的写入口，格式与标准 `printf` 一致。
     *
     * 【格式化能力从哪来】
     *   内核侧自己实现了一套极简 vprintf（见 `DDK/include/printf.h`，
     *   源自 Marco Paland 的 tiny printf，MIT 许可）。它不支持
     *   `%f` 浮点和宽度精度组合等高级特性，只覆盖 `%d %u %x %s %c %p`
     *   加 `%a`（内核特供：接收 ANSI 字符串）。
     * @{
     */

    /**
     * @brief 向内核日志终端输出一行格式化文本
     *
     * @details
     * 【为什么 `%a` 而不是 `%s`】
     *   内核自己的代码里字符串是 CHAR8（ASCII/UTF-8 字节流），
     *   但内核的格式化器还承担着处理宽字符（CHAR16，UEFI 遗留）的场景。
     *   为避免歧义，内核约定 `%a` 专指 8 位字符串，`%s` 留给 16 位。
     *   驱动里传 `const char*` 时请用 `%a`。
     *
     * @param[in] Format 格式化字符串。必须是合法的空终止 ASCII 字符串。
     * @param[in] ...    可变参数，个数与类型必须与 Format 里的占位符严格对应。
     *
     * @note 这是一个"尽力而为"接口：日志写失败不会返回错误，也不会
     *       影响调用者。因此不要用它做任何功能性判断。
     *
     * @warning 不要在高频热路径（例如每次中断都调用）里打日志。
     *          串口输出是同步阻塞的，一次输出可能要几百微秒 ——
     *          在 ISR 里打日志足以造成中断丢失。
     *
     * @warning Format 里声明的类型必须与实参的真实类型一致。
     *          传 `UINT64` 却写 `%d` 会在 x64 上意外地"看起来正常"
     *          （寄存器是 64 位的），但传 `int` 却写 `%p` 会读到脏数据。
     *
     * @par 示例
     * @code
     * XyDbgPrint("驱动初始化完成，设备数 = %u\n", XyGetDeviceCount());
     * XyDbgPrint("文件名: %a\n", "test.bin");
     * @endcode
     */
    void XyDbgPrint(const char* Format, ...);

    /** @} */

    /* ========================================================================
     * [ 板块 4 ] 硬件拓扑台账
     * ====================================================================== */

    /**
     * @defgroup DeviceAPI PCIe 设备台账查询
     * @brief 读取内核在启动期建好的硬件花名册
     * @details
     * 【为什么要有一个台账，而不是让驱动自己去扫总线】
     *   PCIe 配置空间通过 0xCF8/0xCFC 这对 I/O 端口访问。这对端口是
     *   全局共享的 —— 两个 CPU 核心同时发起配置读写会互相踩指针，
     *   读回的数据属于别人。XyOS 因此在启动早期（还是单核的时候）
     *   就把整条总线遍历一遍，把每块设备的配置头解析成
     *   `XYOS_PCI_DEVICE_INFO` 存进台账。之后所有模块都只读台账。
     *
     * 【台账里有什么】
     *   每一条记录包含：Bus/Dev/Func 三元组定位、VendorId/DeviceId、
     *   ClassCode/SubClass 分类、6 个 BAR 基址、以及 Owner 归属标签。
     *   BAR 基址是驱动最关心的东西 —— 它就是寄存器基址。
     * @{
     */

    /**
     * @brief 获取内核建档的外设总数
     *
     * @return UINT32 台账条目数。0 表示内核没扫到任何设备，或者还没扫完。
     *
     * @note 索引的合法范围是 `[0, XyGetDeviceCount())`。
     *       台账在启动完成后是只读的，因此这个值不会在运行期变化，
     *       可以放心缓存在驱动自己的变量里。
     */
    UINT32 XyGetDeviceCount();

    /**
     * @brief 读取单块设备的完整物理画像
     *
     * @details
     * 按索引把台账中的一条记录"脱水"成调用方容易使用的形式。
     * 所有输出参数都是可选的 —— 传 nullptr 表示"我不关心这一项"。
     * 这是刻意设计：大多数驱动只关心 VendorId/DeviceId 和 BAR，
     * 强迫它们准备十个变量是没必要的负担。
     *
     * @param[in]  Index      台账索引，`0 <= Index < XyGetDeviceCount()`。
     * @param[out] Bus        接收 PCI 总线号。
     * @param[out] Dev        接收设备号（0-31）。
     * @param[out] Func       接收功能号（0-7）。
     * @param[out] VendorId   接收厂商 ID。
     * @param[out] DeviceId   接收设备 ID。
     * @param[out] ClassCode  接收基类代码（如 0x01 = 大容量存储控制器）。
     * @param[out] SubClass   接收子类代码（如 0x08 = NVMe）。
     * @param[out] Owner      接收归属标签，标识这块设备已被哪个模块认领。
     * @param[out] OutBarBase 【核心输出】接收 6 个 BAR 的物理基址。
     *                        调用方必须提供【至少 6 个 UINT64】的空间，
     *                        按 BAR0..BAR5 顺序填入。未实现的 BAR 槽位被置 0。
     *
     * @return bool Index 合法且台账可读返回 true；越界或传入无效指针返回 false。
     *
     * @warning `OutBarBase` 的长度不会被校验 —— 内核无法知道调用方给了多大。
     *          传一个只有 3 个元素的数组，内核会往后写 3*8 字节，
     *          踩坏紧随其后的栈变量。这是本接口唯一需要调用方自己守的约定。
     *
     * @par 示例
     * @code
     * UINT64 bars[6] = {0};
     * UINT16 vendor = 0, device = 0;
     * if (XyGetDeviceInfo(i, nullptr, nullptr, nullptr, &vendor, &device,
     *                     nullptr, nullptr, nullptr, bars)) {
     *     XyDbgPrint("设备 %04x:%04x BAR0 = 0x%p\n", vendor, device, bars[0]);
     * }
     * @endcode
     */
    bool XyGetDeviceInfo(UINT32 Index, UINT16* Bus, UINT16* Dev, UINT16* Func, UINT16* VendorId, UINT16* DeviceId, UINT8* ClassCode, UINT8* SubClass, UINT8* Owner, UINT64 OutBarBase[6]);

    /** @} */


    /* ========================================================================
     * [ 板块 5 ] 中断控制
     * ====================================================================== */

    /**
     * @defgroup InterruptAPI 硬件中断挂载与 IRQL 原子性
     * @brief 驱动与硬件中断打交道的全部手段
     * @details
     * 【为什么驱动不能自己写 IDT】
     *   IDT 只有一张，全系统共享。驱动自己去改 IDT 表项，等于直接
     *   覆盖别人的中断入口，必然引爆整机。因此内核提供了"共享中断线"
     *   机制：同一根 Vector 允许多个 ISR 按 Altitude 优先级串联，
     *   由内核负责分发。
     *
     * 【中断与原子性】
     *   驱动和 ISR 之间没有锁就一定有竞态。XyOS 提供的解法是
     *   @ref XyRaiseIrql —— 把当前核心的 IRQL 抬高到硬件中断无法抢占
     *   的水位，从而实现"单核原子"。注意它只保护单核，多核场景还需要
     *   另外的跨核同步，这一点与 Windows 的 KfRaiseIrql 完全一致。
     * @{
     */

    /**
     * @brief 向内核申请一个空闲的中断向量
     *
     * @details
     * 【为什么需要"申请"而不是随便挑一个号】
     *   向量号是稀缺资源，0-31 是 CPU 保留的异常，32-255 才是可用的
     *   硬件中断线。多块设备争抢同一个向量会导致 ISR 串扰。内核维护
     *   一张占用表，由它统一分配。
     *
     * 这个接口主要用于支持 MSI/MSI-X 的 PCIe 设备：驱动拿到一个空闲
     * 向量后，需要自己写 PCI 配置空间的 MSI Capability 结构，把
     * 设备指向这个向量，然后再用 @ref XyConnectInterrupt 挂 ISR。
     *
     * @return UINT32 成功返回可用的独占向量号（32-255）；
     *                向量表耗尽返回 **0**。
     *
     * @warning 返回 0 表示失败，而不是"分配到了 0 号向量"。
     *          0 号是 #DE（除零异常），永远不会被分配给第三方驱动。
     *          因此必须用 `if (vec == 0)` 判失败，不要写成 `if (vec < 0)`。
     *
     * @note 申请到的向量不会自动归还。如果驱动只是临时探测，请在
     *       结束后调用 @ref XyDisconnectInterrupt 把它释放回池子。
     */
    UINT32      XyAllocateFreeVector();

    /**
     * @brief 把驱动的中断处理函数挂到指定的中断向量上（不绑核）
     *
     * @details
     * 【共享中断线的工作方式】
     *   当 Vector N 触发时，内核按 Altitude（从大到小）依次调用挂在
     *   N 上的所有 ISR。因此：
     *   - ISR 必须能忍受"这次中断其实不是我的设备发起的"这种情况。
     *     标准做法是先读自己硬件的状态寄存器，确认不是自己就直接返回。
     *   - Altitude 决定先后。需要第一时间看到中断的设备（例如时钟敏感
     *     的音频设备）应该给更大的值。
     *
     * 【为什么绑定不绑核在这里不暴露】
     *   本函数把目标核心固定为 0xFFFFFFFF（全局/广播），即"哪个核心
     *   收到中断就地在哪个核心处理"。这是绝大多数驱动的期望行为，
     *   也避免了误绑到一个不存在核心导致 ISR 永不触发的陷阱。
     *   如果确实需要把 ISR 钉在某个核心（例如希望 ISR 与该核的
     *   cache 亲和），请使用 @ref XyConnectInterruptEx 。
     *
     * @param[in] Vector   目标中断向量号（32-255）。
     * @param[in] Isr      中断处理回调。签名见 `XYOS_ISR_CALLBACK`。
     * @param[in] Altitude 优先级高度，值越大越先执行。相同 Altitude 时的
     *                     先后顺序由内核实现决定，不可依赖。
     * @param[in] DeviceId 绑定的设备身份码，纯粹用于诊断溯源，可以填 0。
     *
     * @return XYOS_STATUS 0（XYOS_SUCCESS）表示挂载成功，非 0 表示被拒绝：
     *         - 1：调用方身份校验失败
     *         - 2：Vector 越界（必须 32 < Vector <= 255）
     *         - 5：权限不足（挂 Vector 32 的时钟中断需要 SYSTEM 及以上，
     *              挂 32 以上需要 NORMAL 及以上）
     *
     * @warning ISR 运行在中断上下文，【不能】调用任何会阻塞的接口
     *          （@ref XySleep / @ref XyYield / @ref XyAllocatePool）。
     *          也尽量不要在里面打日志。
     *
     * @warning 驱动卸载前【必须】调用 @ref XyDisconnectInterrupt 摘掉 ISR。
     *          否则驱动镜像被卸载后，中断仍然会跳进一段已经被释放的
     *          内存，这是必崩的场景。
     *
     * @see XyConnectInterruptEx, XyDisconnectInterrupt, XyAllocateFreeVector
     */
    XYOS_STATUS XyConnectInterrupt(UINT32 Vector, XYOS_ISR_CALLBACK Isr, UINT32 Altitude, UINT64 DeviceId);

    /**
     * @brief 把驱动的中断处理函数挂到指定向量，并指定中断分发的目标核心
     *
     * @details
     * 与 @ref XyConnectInterrupt 完全一致，唯一区别是 `TargetApicId`
     * 由调用方指定。
     *
     * 【为什么会存在这个重载】
     *   历史原因：早期 `XyConnectInterrupt` 的声明漏掉了 `TargetApicId`
     *   这个参数（内核侧一直是 6 个参数），导致目标核心读到的是一段
     *   未初始化的栈垃圾 —— 表现为"ISR 有时能触发，有时不能，且
     *   内核日志里的绑核信息每次都不同"。这是一次真实的 ABI 事故，
     *   现在通过"旧函数显式补 0xFFFFFFFF + 新函数完整暴露"的方式修复。
     *   详见 `xyos_def.h` 里关于 ABI 事故的复盘章节。
     *
     * @param[in] Vector       目标中断向量号（32-255）。
     * @param[in] Isr          中断处理回调。
     * @param[in] Altitude     优先级高度，值越大越先执行。
     * @param[in] DeviceId     设备身份码，仅用于诊断。
     * @param[in] TargetApicId 目标物理核心的 APIC ID。传 0xFFFFFFFF 表示
     *                         不限定核心（全局/广播），与
     *                         @ref XyConnectInterrupt 行为完全相同。
     *
     * @return XYOS_STATUS 同 @ref XyConnectInterrupt 。
     *
     * @warning 传入不存在的 APIC ID 不会报错，但 ISR 永远不会被调用。
     *          这是本接口最隐蔽的失败模式。
     *
     * @see XyConnectInterrupt, XyDisconnectInterrupt
     */
    XYOS_STATUS XyConnectInterruptEx(UINT32 Vector, XYOS_ISR_CALLBACK Isr, UINT32 Altitude, UINT64 DeviceId, UINT32 TargetApicId);

    /**
     * @brief 从共享中断线上摘除本驱动的 ISR
     *
     * @details
     * 内核把挂在这个 Vector 上、属于当前调用者模块的 ISR 条目全部移除。
     * 其他模块挂的条目不受影响。
     *
     * @param[in] Vector 之前挂载过的中断向量号。
     *
     * @warning 这是驱动卸载流程里的【强制项】。`DriverUnload` 里漏掉这一步，
     *          下次中断触发时 RIP 会跳到已经随驱动镜像一起被回收的地址，
     *          直接 #PF 死机 —— 而且崩溃点与被卸载的驱动看起来毫无关系，
     *          调试成本极高。
     *
     * @warning 摘除是"立即生效"的，函数返回后不会再有新的中断进来，
     *          但如果摘除时 ISR 正在另一个核心上执行，那个实例会跑完。
     *          如果 ISR 会访问驱动卸载后失效的数据，需要在摘除后
     *          额外等待一段时间或加同步。
     *
     * @note 也可以用它主动归还 @ref XyAllocateFreeVector 申请到的向量。
     */
    void        XyDisconnectInterrupt(UINT32 Vector);

    /**
     * @brief 提升当前核心的硬件中断请求级别（IRQL）
     *
     * @details
     * 【IRQL 到底是什么】
     *   CPU 在每个核心上维护一个"当前可接受的中断等级"。硬件中断到达时，
     *   只有等级【严格高于】当前 IRQL 的中断才会被响应，其余全部挂起。
     *   把 IRQL 抬到 2（DISPATCH_LEVEL 等价物），那么所有硬件中断
     *   （通常优先级在 0-1 级）都会被挡在门外，当前核心就获得了
     *   "不会被打断"的执行窗口。
     *
     * 【为什么返回值必须保存】
     *   这是本接口最容易写错的地方。考虑嵌套：
     * @code
     * UINT8 old1 = XyRaiseIrql(2);      // 上升前 IRQL 是 0
     *     UINT8 old2 = XyRaiseIrql(2);  // 上升前 IRQL 是 2
     *     XyLowerIrql(old2);            // 恢复 2 ← 正确
     * XyLowerIrql(old1);                // 恢复 0 ← 正确
     * @endcode
     * 如果把 `XyLowerIrql` 硬编码成 0，内层的恢复会把外层的保护也一起
     * 拆掉，外层代码从此在不设防的状态下运行。
     *
     * @param[in] newIrql 期望抬到的目标等级。传比当前更低的值是无效操作
     *                    （IRQL 只能升，降要用 @ref XyLowerIrql）。
     *
     * @return UINT8 抬升【之前】的 IRQL 快照。必须原样交给
     *               @ref XyLowerIrql 才能正确恢复。
     *
     * @warning 抬升 IRQL 期间禁止调用任何会阻塞的接口（Sleep / Yield /
     *          AllocatePool 等），因为调度器无法在高 IRQL 下换栈。
     *
     * @warning 它只保护【当前核心】。别的核心依然可以并发访问同一份数据，
     *          多核互斥请另外用自旋锁。
     *
     * @warning 忘记配对调用 `XyLowerIrql` 会让这个核心从此不再响应硬件中断，
     *          表现为"整个系统只剩一个核在跑，外设全部失灵"。
     *
     * @see XyLowerIrql
     */
    UINT8       XyRaiseIrql(UINT8 newIrql);

    /**
     * @brief 把 IRQL 恢复回 @ref XyRaiseIrql 记录的旧值
     *
     * @param[in] oldIrql 之前 `XyRaiseIrql` 的返回值。必须是原样传回，
     *                    不要自己算一个值。
     *
     * @warning 传错值（例如传 0）会提前拆掉外层的保护。内核无法检测
     *          这种错误，因为它不知道调用栈上还有几层嵌套。
     *
     * @see XyRaiseIrql
     */
    void        XyLowerIrql(UINT8 oldIrql);

    /**
     * @brief 把一段物理内存改造成 DMA 可用的直通区
     *
     * @details
     * 【默认缓存属性为什么不能直接给 DMA 用】
     *   CPU 侧默认是 Write-Back 缓存。CPU 写数据是写进 cache 的，
     *   物理内存里还是旧值；而 DMA 引擎绕过 cache 直接读物理内存，
     *   于是它读到的是过期数据。反向同理：DMA 写回物理内存后，
     *   CPU 读到的还是 cache 里的旧副本。
     *   解决办法是把这个区间改成 UC（Uncacheable）或者 WC（Write-Combining），
     *   让 CPU 与设备看到同一份内存。
     *
     * 【UC 与 WC 怎么选】
     *   - `WriteCombining = false`（UC）：每次访问都直达内存，绝对一致，
     *     但吞吐量最低。适合小块的、要求强一致的控制结构（命令寄存器、
     *     状态标志）。
     *   - `WriteCombining = true`（WC）：CPU 的多次写会被合并成一次
     *     大块写再刷出去，吞吐量高得多。适合大块的、只写不读的缓冲区
     *     （例如把一段纹理、一段日志推给设备）。
     *     【注意】WC 区间的读是极慢的（一次读要等整个写缓冲排空），
     *     因此不要拿 WC 区间做"写完再读回来校验"这种事。
     *
     * @param[in] PhysicalAddress 要改造的内存起始【物理】地址。
     * @param[in] Size            覆盖的总字节数。
     * @param[in] WriteCombining  true 用 WC，false 用 UC。
     *
     * @return bool 改造成功并完成 TLB 同步返回 true；地址非法或跨度过大返回 false。
     *
     * @warning 必须用物理地址。传虚拟地址在恒等映射下碰巧能工作，
     *          一旦开启分页就会改到完全无关的内存。
     *
     * @warning 这个函数会修改页表项并刷 TLB。如果目标区间正在被其他核心
     *          访问，改造瞬间的行为是未定义的。请在设备启动前完成改造。
     *
     * @see XyUnmapMemoryAsDma
     */
    bool XyMapMemoryAsDma(UINT64 PhysicalAddress, UINT64 Size, bool WriteCombining);

    /**
     * @brief 撤销 DMA 直通属性，把内存恢复成正常的 Write-Back
     *
     * @details
     * 与 @ref XyMapMemoryAsDma 严格配对。设备停止工作后应尽快恢复，
     * 否则这段内存一直是 UC/WC，CPU 访问它比正常慢一个数量级。
     *
     * @param[in] PhysicalAddress 之前改造时的起始物理地址，必须完全一致。
     * @param[in] Size            之前改造时的跨度，必须完全一致。
     *
     * @warning 地址或跨度与改造时不一致，会导致部分区间停留在 UC/WC，
     *          或者误伤相邻的正常内存。建议把这两个值一起存在驱动自己的
     *          上下文结构体里。
     *
     * @see XyMapMemoryAsDma
     */
    void XyUnmapMemoryAsDma(UINT64 PhysicalAddress, UINT64 Size);

    /**
     * @brief 让【所有】CPU 核心的 TLB 全部失效并等待确认
     *
     * @details
     * 【为什么刷 TLB 需要惊动所有核心】
     *   每个核心有自己私有的 TLB 缓存。你改了一个页表项，只能保证
     *   当前核心的 TLB 会更新，其他核心的 TLB 里还留着旧映射。
     *   内核因此通过 IPI（核间中断）通知其他核心各自刷一遍，
     *   并阻塞到所有核心都回复 ACK 才返回。
     *
     * @note 这是"重炮"操作。如果你只是想刷某一个核心，用
     *       @ref XyFlushTlbTarget 会快得多 —— 全刷要等所有核心
     *       都进一次 IPI 处理，在 64 核机器上是毫秒级开销。
     *
     * @warning 调用时会阻塞，因此不能在关中断或高 IRQL 状态下调用
     *          （否则自己收不到/处理不了自己的 IPI，死锁）。
     *
     * @see XyFlushTlbTarget
     */
    void XyFlushTlbAll();

    /**
     * @brief 只让指定的一个核心刷 TLB
     *
     * @details
     * 向目标核心发一条 IPI，等它刷完回 ACK。比全刷快得多，适用于
     * "只有这个核心会访问这块内存"的场景（例如绑核线程的私有缓冲）。
     *
     * @param[in] TargetApicId 目标核心的 APIC ID。
     *
     * @warning 传入自己的 APIC ID 是合法的（内核会退化成本地刷新），
     *          但传入一个不存在的 ID 会导致永久等待。
     *
     * @see XyFlushTlbAll
     */
    void XyFlushTlbTarget(UINT32 TargetApicId);

    /** @} */


    /* ========================================================================
     * [ 板块 6 ] PCIe 配置空间穿透
     * ====================================================================== */

    /**
     * @defgroup PciConfig 配置空间直读直写
     * @brief 绕过台账，直接碰硬件的配置寄存器
     * @details
     * 【什么时候需要它】
     *   台账只记录了启动期解析出的标准配置头。以下场景必须直接读写：
     *   - 访问 Capability 链（MSI/MSI-X、PCIe 电源管理、厂商私有扩展）
     *   - 在设备运行期动态改 BAR / 命令寄存器
     *   - 探测台账里没有的热插拔设备
     *
     * 【端口访问的并发问题】
     *   0xCF8/0xCFC 是全局端口。两个核心同时发起配置访问会互相踩，
     *   内核在实现里用了自旋锁串行化。因此本组接口可以多核并发调用，
     *   不会读到别人的数据。
     * @{
     */

    /**
     * @brief 读取 32 位 PCI 配置寄存器
     *
     * @param[in] Bus    目标总线号（0-255）。
     * @param[in] Dev    目标设备号（0-31）。
     * @param[in] Func   目标功能号（0-7）。
     * @param[in] Offset 寄存器在配置空间内的偏移，【必须 4 字节对齐】。
     *
     * @return UINT32 读回的 32 位原始值。设备不存在时返回 0xFFFFFFFF ——
     *                这是 PCI 规范定义的"无人应答"值。
     *
     * @warning 无法区分"设备不存在"与"寄存器本来就是 0xFFFFFFFF"。
     *          需要精确判定时，请先用 VendorId（偏移 0）确认设备存在。
     *
     * @warning Offset 不对齐时，硬件的行为是未定义的（x86 实现上通常
     *          会把低 2 位丢弃，读回对齐后的那个双字）。内核不校验，
     *          调用方必须自己保证。
     *
     * @see XyPciWriteConfig32
     */
    UINT32 XyPciReadConfig32(UINT16 Bus, UINT16 Dev, UINT16 Func, UINT16 Offset);

    /**
     * @brief 写入 32 位 PCI 配置寄存器
     *
     * @details
     * 典型用途：
     * @code
     * // 开启 Bus Master + Memory Space，让设备可以发起 DMA
     * UINT32 cmd = XyPciReadConfig32(b, d, f, 0x04);
     * XyPciWriteConfig32(b, d, f, 0x04, cmd | 0x6);
     * @endcode
     *
     * @param[in] Bus    目标总线号。
     * @param[in] Dev    目标设备号。
     * @param[in] Func   目标功能号。
     * @param[in] Offset 寄存器偏移，必须 4 字节对齐。
     * @param[in] Value  要写入的 32 位值。
     *
     * @warning 【高危】写错配置空间会让设备从总线上直接消失，或者篡改
     *          到相邻功能/设备的 BAR，造成物理地址冲突。写之前务必
     *          先 Read 一遍，只改需要改的位，不要整体覆盖。
     *
     * @warning 写 0x04（Command 寄存器）时关闭 Bus Master 会立刻中止
     *          设备正在进行的 DMA 传输，可能造成数据损坏。
     *
     * @see XyPciReadConfig32
     */
    void XyPciWriteConfig32(UINT16 Bus, UINT16 Dev, UINT16 Func, UINT16 Offset, UINT32 Value);

    /** @} */

    /* ========================================================================
     * [ 板块 7 ] 虚拟机内省引擎（VMI）
     * ====================================================================== */

    /**
     * @defgroup VmiCoreAPI 虚拟机内省底座
     * @brief 不看宿主机 Windows 任何内核 API，纯粹靠读物理内存走出内核结构
     * @details
     * 【VMI 是怎么做到的】
     *   正常情况下想读另一个进程的内存，需要目标系统配合（`ReadProcessMemory`
     *   之类的系统调用）。VMI 反过来：站在虚拟机监控器（hypervisor）的位置，
     *   利用"我能读物理内存"这一条特权，加上"我知道 Windows 的页表格式"
     *   这一条知识，自己动手把虚拟地址翻译成物理地址，然后直接读。
     *
     *   两次翻译：
     *   1. Guest VA --(Guest CR3 + 4 级页表漫游)--> Guest PA
     *   2. Guest PA --(宿主页表的恒等/偏移映射)--> 宿主可读的地址
     *   第 2 步由内核完成，驱动拿到的就是可解引用的指针。
     *
     * 【为什么每个函数都要显式传 GuestCr3】
     *   每个 Windows 进程有独立的 CR3。想读 A 进程的虚拟地址，就必须用
     *   A 的 CR3 去翻译；用 B 的 CR3 翻译出来是完全无关的物理页。
     *   内核不替你猜，强制显式传入，避免"读到的 PE 头看起来对、实际是别人的"
     *   这种极难察觉的错误。
     *
     * 【为什么有 *GuestKernel 系列可以省掉 CR3】
     *   Windows 的内核地址空间（高 128TB）在所有进程的页表里是共享的，
     *   用的是同一份 PML4 上半区。所以读内核地址不需要关心当前是哪个进程，
     *   内核直接用自己的 CR3 就够了。
     *
     * @warning 所有 `Read` / `Write` 都必须做好失败准备。漫游目标可能
     *          已经被换出到磁盘（present 位为 0）、可能指向 MMIO 空洞、
     *          也可能中途被目标系统改掉。内核在实现里加了 SEH 保护，
     *          读不到就返回 false，但驱动仍然必须检查返回值。
     * @{
     */

    /**
     * @brief 按 CR3 读取 Guest 虚拟内存
     *
     * @details
     * 内核自己完成页表漫游，并且处理了跨页：如果请求的区间横跨两个
     * 物理页，内核会分两段读，不会因为不连续而返回半截数据。
     *
     * @param[in]  GuestCr3 目标进程的物理页表基址（DirBase）。可以用
     *                      @ref XyVmiGetProcessCr3 从 EPROCESS 里取。
     * @param[in]  GuestVa  目标进程地址空间里的起始虚拟地址。
     * @param[out] Buffer   宿主机侧的接收缓冲区，长度必须 >= Size。
     * @param[in]  Size     要读取的字节数。
     *
     * @return bool 完整读满 Size 字节返回 true；任何一页不可读返回 false
     *              （此时 Buffer 里可能已经有部分数据被写入，不要依赖它）。
     *
     * @warning 这是"原子性为零"的读取。目标系统在读取过程中可能正在
     *          修改同一块内存，读回的数据可能是新旧混合的。需要一致性
     *          快照时，请自己读两遍比对。
     *
     * @see XyVmiWriteMemory, XyVmiTranslateVaToPa, XyVmiReadProcessMemory
     */
    bool   XyVmiReadMemory(UINT64 GuestCr3, UINT64 GuestVa, void* Buffer, UINT64 Size);

    /**
     * @brief 按 CR3 覆写 Guest 虚拟内存
     *
     * @details
     * 与读取走同一套页表漫游，区别是最终对宿主机侧的物理页做写操作。
     * 注意它写的不是"目标进程的虚拟地址空间"，而是"目标进程那一页
     * 对应的物理内存" —— 因此即使目标页在 Windows 侧是只读的，
     * 这里也能写进去（页表权限只约束 Guest 自己）。
     *
     * @param[in] GuestCr3 目标进程的物理页表基址。
     * @param[in] GuestVa  目标起始虚拟地址。
     * @param[in] Buffer   宿主机侧的源数据，长度必须 >= Size。
     * @param[in] Size     要写入的字节数。
     *
     * @return bool 写入成功返回 true；目标页不可访问返回 false。
     *
     * @warning 【高危】写错地址会直接破坏目标系统的代码或内核结构。
     *          建议先用 @ref XyVmiTranslateVaToPa 确认地址确实映射到了
     *          预期的物理页，再动手写。
     *
     * @warning 写完之后目标 Guest 的 CPU cache 里可能还是旧数据
     *          （Guest 不知道物理内存被动过）。如果目标对这段数据
     *          有缓存，需要额外的 cache 一致性处理。
     *
     * @see XyVmiReadMemory, XyVmiWriteProcessMemory
     */
    bool   XyVmiWriteMemory(UINT64 GuestCr3, UINT64 GuestVa, const void* Buffer, UINT64 Size);

    /**
     * @brief 把 Guest 虚拟地址翻译成物理地址
     *
     * @details
     * 纯手工 4 级页表漫游：PML4E -> PDPTE -> PDE -> PTE。
     * 【大页处理】是这里的难点：Windows 大量使用 2MB 页（PDE 的 PS 位置 1）
     * 甚至 1GB 页（PDPTE 的 PS 位置 1）。在这两种情况下，下一级页表
     * 根本不存在，低位的地址提取方式也不一样。内核把这三种情况分别处理了。
     *
     * @param[in] GuestCr3 漫游起点的物理地址（顶层 PML4 表基址）。
     * @param[in] GuestVa  待翻译的 64 位虚拟地址。
     *
     * @return UINT64 翻译成功返回物理地址；任何一级 present 位为 0 返回 0。
     *
     * @warning 返回值 0 有歧义：既可能是"翻译失败"，也可能是"确实翻译到了
     *          物理地址 0"。物理地址 0 是实模式的 IVT，正常 Guest 不会
     *          映射它，所以实践上把它当失败处理是安全的。需要严谨判定
     *          时，请改用 @ref XyVmiReadMemory 并检查返回值。
     *
     * @note 这个函数只做翻译，不读内存，因此极快，可以在循环里调用。
     *
     * @see XyVmiReadMemory
     */
    UINT64 XyVmiTranslateVaToPa(UINT64 GuestCr3, UINT64 GuestVa);

    /**
     * @brief 读取宿主 Windows 内核空间内存（无需 CR3）
     *
     * @details
     * 因为内核地址空间在所有进程间共享，所以不需要指定 CR3。
     * 内部直接用内核自己的页表做翻译，比 @ref XyVmiReadMemory 少一次
     * 层级的间接寻址，更快。
     *
     * @param[in]  GuestVa 目标 Windows 内核虚拟地址（通常是 0xFFFF8000_00000000 以上）。
     * @param[out] Buffer  宿主机侧接收缓冲区。
     * @param[in]  Size    读取字节数。
     *
     * @return bool 成功返回 true。
     *
     * @warning 只对内核空间有效。传一个用户态地址进来会翻译失败返回 false。
     *
     * @see XyVmiWriteGuestKernel, XyVmiReadMemory
     */
    bool   XyVmiReadGuestKernel(UINT64 GuestVa, void* Buffer, UINT64 Size);

    /**
     * @brief 覆写宿主 Windows 内核空间内存（无需 CR3）
     *
     * @param[in] GuestVa 目标 Windows 内核虚拟地址。
     * @param[in] Buffer  宿主机侧源数据。
     * @param[in] Size    写入字节数。
     *
     * @return bool 成功返回 true。
     *
     * @warning 【极高危】改写 Windows 内核的代码或关键结构，几乎必然
     *          导致宿主机蓝屏或静默数据损坏。仅在明确知道后果时使用。
     *          写之前建议先 @ref XyVmiReadGuestKernel 读回原值备份。
     *
     * @see XyVmiReadGuestKernel
     */
    bool   XyVmiWriteGuestKernel(UINT64 GuestVa, const void* Buffer, UINT64 Size);

    /**
     * @brief 按 PID 找到目标进程的 EPROCESS 虚拟地址
     *
     * @details
     * 从内核的全局进程链表（`PsActiveProcessHead`）出发，沿着每个
     * EPROCESS 里的 `ActiveProcessLinks` 双向链表一路走，比对
     * `UniqueProcessId` 字段。找到即返回该 EPROCESS 的虚拟基址。
     *
     * 【为什么返回的是"虚拟地址"而不是"指针"】
     *   这个地址属于 Guest 的地址空间，宿主侧不能直接解引用。
     *   拿到之后必须交给 @ref XyVmiReadMemory 之类才能读其中的内容。
     *
     * @param[in] ProcessId 目标 PID。
     *
     * @return UINT64 命中返回 EPROCESS 虚拟基址；未命中（进程不存在或
     *                已退出）返回 0。
     *
     * @note 依赖内核构建的偏移量字典。如果没有调用过 `InitProfile`，
     *       所有偏移都是 0，本函数会把内存读得乱七八糟然后返回 0。
     *
     * @see XyVmiGetEprocessByName, XyVmiGetProcessCr3
     */
    UINT64 XyVmiGetEprocessBase(UINT32 ProcessId);

    /**
     * @brief 按进程名找到目标进程的 EPROCESS 虚拟地址
     *
     * @details
     * 与 @ref XyVmiGetEprocessBase 走同一条链表，只是比对的是
     * EPROCESS 里的 `ImageFileName`（一个 15 字节的定长数组）。
     *
     * @param[in] ProcessName 进程镜像名，例如 `"notepad.exe"`。
     *                        最长只比对 15 个字符，区分大小写。
     *
     * @return UINT64 命中返回 EPROCESS 虚拟基址；未命中返回 0。
     *
     * @warning 只有 15 个字符的空间，因此超长名字会被截断，可能误匹配。
     *          另外系统进程（System、Registry）的 ImageFileName 可能为空，
     *          按名字找不到，只能按 PID 找。
     *
     * @see XyVmiGetEprocessBase
     */
    UINT64 XyVmiGetEprocessByName(const char* ProcessName);

    /**
     * @brief 从 EPROCESS 里取出该进程的物理页表基址（CR3）
     *
     * @details
     * CR3 藏在 EPROCESS 头部内嵌的 `KPROCESS.DirectoryTableBase` 里，
     * 内核按偏移量直接读出来。
     *
     * @param[in] EprocessVa 目标进程的 EPROCESS 虚拟地址
     *                       （由 @ref XyVmiGetEprocessBase 等方法取得）。
     *
     * @return UINT64 成功返回物理 CR3；EprocessVa 为 0 或读取失败返回 0。
     *
     * @note 返回的 CR3 只包含低 12 位以上的页帧号部分，低位标志位
     *       在 Guest 视角下无意义，交给 @ref XyVmiReadMemory 时会自动忽略。
     *
     * @par 典型的"按 PID 读内存"三步曲
     * @code
     * UINT64 ep  = XyVmiGetEprocessBase(pid);
     * if (!ep) return;
     * UINT64 cr3 = XyVmiGetProcessCr3(ep);
     * if (!cr3) return;
     * UINT8 buf[64];
     * XyVmiReadMemory(cr3, va, buf, sizeof(buf));
     * @endcode
     * 这三步已经被封装成 @ref XyVmiReadProcessMemory。
     *
     * @see XyVmiGetEprocessBase, XyVmiReadMemory, XyVmiReadProcessMemory
     */
    UINT64 XyVmiGetProcessCr3(UINT64 EprocessVa);

    /**
     * @brief 按进程名取 PID
     *
     * @details
     * 走的是与 @ref XyVmiGetEprocessByName 相同的链表，但只返回
     * `UniqueProcessId` 字段。
     *
     * @param[in] ProcessName 进程镜像名，区分大小写，最多 15 字符。
     *
     * @return UINT32 命中返回 PID；未命中返回 0。
     *
     * @warning 返回值 0 有歧义：Windows 的 PID 0 是 Idle 进程，确实存在。
     *          仅凭 0 判定失败是不严谨的，需要确认时请用
     *          @ref XyVmiGetEprocessByName 二次校验。
     *
     * @see XyVmiGetEprocessByName
     */
    UINT32 XyVmiGetProcessIdByName(const char* ProcessName);

    /**
     * @brief 按 PID + 模块名取出模块在目标进程里的加载基址
     *
     * @details
     * 完整路径是：EPROCESS -> PEB -> Ldr -> InLoadOrderModuleList ->
     * 逐个 `_LDR_DATA_TABLE_ENTRY` 比对 `BaseDllName`。
     * 每一步都是一次跨地址空间的间接寻址，任何一环失败就返回 0。
     *
     * @param[in] ProcessId  目标进程 PID。
     * @param[in] ModuleName 模块名，例如 `"kernel32.dll"`、
     *                       `"client.dll"`。不区分大小写。
     *
     * @return UINT64 命中返回该模块在目标进程地址空间中的虚拟基址（即
     *                PE 头的 `ImageBase`）；未命中或中途失败返回 0。
     *
     * @warning 返回的是 Guest 虚拟地址，宿主侧不能直接解引用。
     *          想读模块内容请配合 @ref XyVmiReadProcessMemory 。
     *
     * @warning 对于 32 位进程（Wow64），PEB 结构布局不同，本接口
     *          只在 64 位进程上可靠。
     *
     * @par 示例
     * @code
     * UINT64 base = XyVmiGetModuleBaseByName(pid, "kernel32.dll");
     * if (base) {
     *     UINT8 mz[2];
     *     XyVmiReadProcessMemory(pid, base, mz, 2);   // 应该是 'M','Z'
     * }
     * @endcode
     *
     * @see XyVmiReadProcessMemory
     */
    UINT64 XyVmiGetModuleBaseByName(UINT32 ProcessId, const char* ModuleName);

    /** @} */


    /* ========================================================================
     * [ 板块 8 ] SEH 底层基石与符号链接
     * ====================================================================== */

    /**
     * @defgroup SehBase SEH 异常保护底层基石
     * @brief 供 `kernel_try` / `kernel_except` 宏使用，驱动开发者不要直接调用
     * @details
     * 【为什么裸机内核需要自己的 SEH】
     *   Windows 上除零、访问空指针，是"进程崩溃"，操作系统把进程杀掉就完事了。
     *   裸机内核里没有"进程"这个隔离层 —— 内核里一次 `*(volatile int*)0 = 1;`
     *   就是把整机停机。因此 XyOS 必须在 #PF / #DE 发生时，能把出错的
     *   执行流从深层的函数调用里"救"回到一个安全的落点。
     *
     *   实现方式是：内核接管 IDT 里的异常入口，捕获到异常时把保存的
     *   `XYOS_TRAP_FRAME` 里的 RIP/RSP 改写成调用方预先登记的安全地址，
     *   于是 `iretq` 之后 CPU 直接跳到安全落点继续执行，异常现场被丢弃。
     *
     * 【这三个函数的分工】
     *   - @ref XyEnterCriticalSection ：登记安全落点，返回进入时的 RFLAGS
     *   - @ref XyExecuteGuardedCode  ：在保护下执行用户代码，异常时返回
     *   - @ref XyLeaveCriticalSection：注销登记并恢复 RFLAGS
     *
     * @note 驱动开发者【不要直接调用这三个】，直接用 `kernel_try` /
     *       `kernel_except` 宏即可，详见 `xyos_seh.h`。
     * @{
     */

    /**
     * @brief 登记异常安全落点，进入被保护状态
     *
     * @param[in] ctx SEH 上下文结构（实际类型是 `kernel_exception`），
     *                必须位于被保护代码的栈帧上，不能是堆或全局变量。
     *
     * @return UINT64 进入前的 RFLAGS 快照，必须原样交给
     *                @ref XyLeaveCriticalSection。
     *
     * @warning `ctx` 的生命周期必须覆盖整个被保护区间。如果它被放在堆上
     *          然后提前释放，异常发生时内核会往一片已释放的内存里写现场。
     */
    UINT64 XyEnterCriticalSection(void* ctx);

    /**
     * @brief 注销安全落点，恢复进入前的 CPU 状态
     *
     * @param[in] old_rflags @ref XyEnterCriticalSection 的返回值。
     */
    void   XyLeaveCriticalSection(UINT64 old_rflags);

    /**
     * @brief 在 SEH 保护下执行一段代码
     *
     * @param[in] Context  透传给 Thunk 的不透明指针。
     * @param[in] Thunk    要执行的代码，签名固定 `void __cdecl (void*)`。
     * @param[out] pSafeRip 异常发生时内核改写 RIP 用的落点地址。
     * @param[out] pSafeRsp 异常发生时内核改写 RSP 用的落点栈指针。
     *
     * @warning 第 3、4 个参数指向的变量必须在异常发生时仍然有效，
     *          因此只能是被保护代码所在栈帧上的局部变量。
     */
    void   XyExecuteGuardedCode(void* Context, void(__cdecl* Thunk)(void*), UINT64* pSafeRip, UINT64* pSafeRsp);

    /** @} */

    /**
     * @defgroup SymLinkAPI 驱动符号链接
     * @brief 让 Ring-3 程序能找到这个驱动
     * @details
     * 【符号链接是什么】
     *   内核里的驱动对象本身没有名字，Ring-3 程序（通过 `Xydll`）
     *   没法直接"打开"它。符号链接是给驱动起一个可被 Ring-3 解析的名字，
     *   形如 `\DosDevices\MyDevice`。Ring-3 对这个名字发起
     *   `CreateFile` / `DeviceIoControl`，内核再路由到对应的驱动。
     *
     * 【为什么必须显式创建/删除】
     *   符号链接是全局命名空间里的一条记录。驱动卸载时如果忘了删，
     *   这条记录会一直指向一块已被回收的内存，下一次 Ring-3 打开它
     *   就会踩空。因此 `DriverUnload` 里必须调用
     *   @ref XyDeleteSymbolicLink 。
     * @{
     */

    /**
     * @brief 创建符号链接
     *
     * @param[in] LinkName     Ring-3 可见的名字，例如 `"\\DosDevices\\MyDev"`。
     *                         注意 C 字符串里要双写反斜杠。
     * @param[in] DriverObject 当前驱动的对象指针，由 `DriverEntry` 传入。
     *                         内核用它把链接绑定到本驱动。
     *
     * @return XYOS_STATUS 0 表示成功。非 0 通常意味着名字已被占用
     *         （上一个驱动没清理干净）或权限不足。
     *
     * @warning 名字冲突时不会自动覆盖，会直接失败。如果调试时反复
     *          加载卸载驱动，很可能撞上上次残留的链接。
     *
     * @see XyDeleteSymbolicLink
     */
    XYOS_STATUS XyCreateSymbolicLink(const char* LinkName, XYOS_DRIVER_OBJECT* DriverObject);

    /**
     * @brief 删除符号链接
     *
     * @param[in] LinkName 之前创建时用的同一个名字，必须完全一致。
     *
     * @warning 这是 `DriverUnload` 的【强制项】，与 @ref XyDisconnectInterrupt
     *          同等重要。漏掉会导致下次加载驱动时创建同名链接失败。
     *
     * @see XyCreateSymbolicLink
     */
    void XyDeleteSymbolicLink(const char* LinkName);

    /** @} */

    /* ========================================================================
     * [ 板块 8.5 ] 受控文件子系统 (句柄管理/权限申请/共享锁/目录操作) 与双模 INI 配置
     * ====================================================================== */

    /**
     * @defgroup FileSubsystemAPI 受控文件子系统与句柄管理 API
     * @brief 由主内核 `xyoskrnl` (`proxy_fs`) 统一权限审查、共享锁仲裁与生命周期托管的文件/目录操作接口
     * @details
     * 【为什么文件操作不能直接调底层 FAT32 函数，而必须向内核申请句柄】
     *   在多核、多驱动并行的裸机微内核环境中，如果允许任意第三方驱动直接按路径读写
     *   底层磁盘扇区或 FAT32 簇链，会引发三个灾难性后果：
     *   1. **系统核心资产被篡改**：恶意或有 bug 的驱动可能覆写 `\EFI\BOOT\bootx64.efi`、
     *      `xyoskrnl.efi` 或内核全局配置 `XyConfig.ini`；
     *   2. **并发写踩踏与数据撕裂**：两个驱动同时向同一个日志文件或数据文件写入，
     *      没有内核级文件控制块（FCB）与共享模式锁（Share Mode）仲裁，文件簇链与目录项会直接损坏；
     *   3. **驱动卸载后的锁泄漏**：第三方驱动异常退出或通过 `UnloadDriver` 卸载时，
     *      若不经过内核句柄表登记，其占用的文件锁永远无法自动回收。
     *
     * 【句柄与共享锁的工作模型（对标 Windows NT IoCreateFile）】
     *   - **第一步（申请句柄與权限）**：无论是操作**现有文件**还是创建**任意后缀名的新文件**
     *     （`.txt`/`.ini`/`.bin`/`.dat`/`.log`/`.cfg`/`.fw` 等），都必须先调用 @ref XyOpenFile
     *     传入期望权限（`DesiredAccess`）、共享模式（`ShareMode`）与创建处置策略（`CreationDisposition`）；
     *   - **第二步（游标读写與定位）**：使用返回的 `XYOS_FILE_HANDLE` 调用 @ref XyReadFile 、
     *     @ref XyWriteFile 、@ref XySeekFile ；内核为每个句柄独立维护 64 位读写游标（`CurrentOffset`），
     *     并在底层通过 `FsMgr` 自动识别当前处于 **UEFI 引导期** 还是 **ExitBootServices 后的裸机 FAT32 运行期**；
     *   - **第三步（释放句柄）**：操作完成后调用 @ref XyCloseFile 释放句柄与共享锁；若驱动卸载时忘记关闭，
     *     内核 `Proxy_UnregisterModule` 会自动遍历并强制回收该驱动名下的所有遗留文件句柄。
     * @{
     */

    /**
     * @brief 查询统一双模文件系统（`FsMgr`）当前是否已挂载就绪
     *
     * @details
     * XyOS 的文件系统横跨两个截然不同的硬件阶段：
     * - **阶段 1（UEFI 引导期）**：底层由 UEFI `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` 提供服务；
     * - **阶段 2（Post-Exit 裸机运行期）**：UEFI 固件消亡后，底层无缝切换至 `XhciMgr` 接管的
     *   USB 大容量存储设备（BOT/SCSI）与 `FsMgr` 自研裸机 VFAT/FAT32 引擎。
     *
     * 本函数用于探测当前时刻任意一端是否已经准备就绪。
     *
     * @return bool 文件系统可用返回 true；底层存储尚未完成挂载返回 false。
     *
     * @note 在普通第三方驱动的 `DriverEntry` 执行时，文件系统通常已经就绪；
     *       但若驱动在极早期回调中尝试读写文件，应先调用本函数判真。
     *
     * @see XyFsGetVolumeInfo
     */
    bool             XyFsIsReady();

    /**
     * @brief 获取当前挂载卷的几何参数与运行后端模式
     *
     * @details
     * 将当前活跃文件系统卷的详细状态（总容量、簇大小、每簇扇区数、分区起始 LBA、
     * 卷标名称以及当前处于 UEFI 模式还是裸机 FAT32 模式）填入 `OutInfo`。
     *
     * @param[out] OutInfo 指向调用方分配的 `XYOS_FS_VOLUME_INFO` 结构体，不可为 nullptr。
     *                     其中 `BackendMode == 1` 代表 UEFI 模式，`BackendMode == 2` 代表裸机 FAT32 模式。
     *
     * @return bool 成功填充卷信息返回 true；文件系统未就绪或 `OutInfo` 为 nullptr 返回 false。
     *
     * @see XyFsIsReady
     */
    bool             XyFsGetVolumeInfo(XYOS_FS_VOLUME_INFO* OutInfo);

    /**
     * @brief 向主内核申请打开现有文件或创建新文件，获取受控文件句柄
     *
     * @details
     * 【为什么所有文件读写都必须从这个函数开始】
     *   `XyOpenFile` 是 XyOS 文件子系统权限收束的核心闸门。调用发生时，`xyoskrnl`
     *   的 `Proxy_FsOpenFile` 会依次执行以下五道审查：
     *   1. **调用者身份核验**：反查驱动模块的 `XYOS_HANDLE`，拒绝未注册模块（`XY_PRIV_UNTRUSTED`）；
     *   2. **路径规范化与穿越拦截**：自动将 `/` 转为 `\`、折叠多余斜杠，若发现 `..` 越界穿越直接拦截；
     *   3. **系统核心文件写保护**：对于普通驱动（`XY_PRIV_NORMAL`），严禁以写入、截断或删除权限打开
     *      `\EFI\BOOT\*.efi`、`*.sys`、`XyConfig.ini`、`KernelLog.txt` 及 `XyCrashDump.txt`；
     *   4. **共享模式冲突矩阵校验（Share Access Matrix）**：
     *      - 若现有句柄以 `XYOS_FILE_SHARE_NONE (0)` 独占打开该文件，任何后续打开请求一律拒绝；
     *      - 若本次请求包含 `XYOS_FILE_ACCESS_WRITE` 或 `APPEND`，则所有已打开句柄必须均允许 `XYOS_FILE_SHARE_WRITE`；
     *      - 若本次请求独占（`ShareMode == XYOS_FILE_SHARE_NONE`），则当前该文件上不能有任何其他未关闭句柄；
     *   5. **创建处置策略执行（CreationDisposition）**：
     *      - `XYOS_FILE_CREATE_NEW (1)`：仅当文件不存在时创建；若文件已存在则失败返回 `0`；
     *      - `XYOS_FILE_CREATE_ALWAYS (2)`：无论文件是否存在均创建新文件；若已存在则清空截断为 0 字节；
     *      - `XYOS_FILE_OPEN_EXISTING (3)`：仅打开现有文件；若文件不存在则失败返回 `0`；
     *      - `XYOS_FILE_OPEN_ALWAYS (4)`：若文件存在则直接打开，若不存在则自动创建 0 字节新文件；
     *      - `XYOS_FILE_TRUNCATE_EXISTING (5)`：打开现有文件并立即将其内容清空为 0 字节（必须同时申请写权限）。
     *
     * @param[in] Path                以 `\` 开头的绝对文件路径（支持任意后缀名，如 `"\\EFI\\BOOT\\Xy_Os\\my_data.bin"`）。
     * @param[in] DesiredAccess       申请的访问权限掩码，可按位或组合：
     *                                - `XYOS_FILE_ACCESS_READ (0x01)`：允许读取数据；
     *                                - `XYOS_FILE_ACCESS_WRITE (0x02)`：允许任意偏移覆写与截断；
     *                                - `XYOS_FILE_ACCESS_APPEND (0x04)`：每次写入强制原子定位到文件末尾；
     *                                - `XYOS_FILE_ACCESS_DELETE (0x08)`：允许删除权限；
     *                                - `XYOS_FILE_ACCESS_READWRITE (0x03)`：同时具备读写权限。
     * @param[in] ShareMode           共享锁模式掩码，决定其他句柄在当前句柄未关闭前可执行的操作：
     *                                - `XYOS_FILE_SHARE_NONE (0x00)`：**排他独占模式**（禁止任何其他句柄同时打开）；
     *                                - `XYOS_FILE_SHARE_READ (0x01)`：允许其他句柄只读打开；
     *                                - `XYOS_FILE_SHARE_WRITE (0x02)`：允许其他句柄并发写入；
     *                                - `XYOS_FILE_SHARE_DELETE (0x04)`：允许文件被删除或重命名。
     * @param[in] CreationDisposition 创建与打开处置策略（取值 `XYOS_FILE_CREATE_NEW` .. `XYOS_FILE_TRUNCATE_EXISTING`）。
     *
     * @return XYOS_FILE_HANDLE 成功返回非 0 的 64 位受控文件句柄；权限被拒、共享锁冲突、路径非法或文件不存在时
     *                          返回 `XYOS_INVALID_FILE_HANDLE (0)`。
     *
     * @warning 返回值 `0`（`XYOS_INVALID_FILE_HANDLE`）代表失败。每次调用后必须检查返回值非 0 后再进行读写。
     * @warning 不能用本函数打开文件夹（目录）。遍历目录请使用 @ref XyListDirectory 。
     *
     * @par 示例：以独占读写模式打开现有数据文件
     * @code
     * XYOS_FILE_HANDLE hFile = XyOpenFile(
     *     "\\EFI\\BOOT\\Xy_Os\\driver_state.dat",
     *     XYOS_FILE_ACCESS_READWRITE,
     *     XYOS_FILE_SHARE_NONE,       // 排他独占，防止其他驱动并发读写
     *     XYOS_FILE_OPEN_ALWAYS       // 存在则打开，不存在则自动创建
     * );
     * if (hFile != XYOS_INVALID_FILE_HANDLE) {
     *     UINT64 written = 0;
     *     XyWriteFile(hFile, &myState, sizeof(myState), &written);
     *     XyCloseFile(hFile);
     * }
     * @endcode
     *
     * @see XyCloseFile, XyReadFile, XyWriteFile, XySeekFile, XyCreateFile, XyOpenFileReadOnly, XyOpenFileExclusive
     */
    XYOS_FILE_HANDLE XyOpenFile(const char* Path, UINT32 DesiredAccess, UINT32 ShareMode, UINT32 CreationDisposition);

    /**
     * @brief 关闭并释放内核签发的受控文件句柄，同时解除其持有的文件共享/独占锁
     *
     * @details
     * 内核校验调用者是否为该 `FileHandle` 的合法持有者（防止 A 驱动恶意关闭 B 驱动的句柄），
     * 校验通过后将该句柄从内核句柄表中移除，并递减对应文件控制块（FCB）的打开引用计数。
     * 当最后一个句柄关闭时，该文件上的共享模式限制自动解除。
     *
     * @param[in] FileHandle 由 @ref XyOpenFile 返回的合法文件句柄。
     *
     * @return bool 成功关闭返回 true；句柄无效、已关闭或不属于当前驱动模块返回 false。
     *
     * @warning 严禁对同一个句柄重复调用 `XyCloseFile`，也不要在关闭后继续使用该句柄。
     * @note 即使驱动因异常退出并在卸载时遗漏了 `XyCloseFile`，主内核也会在卸载流程中兜底回收，
     *       但良好的工程实践仍要求随用随关，避免长期占用独占锁阻塞其他模块。
     *
     * @see XyOpenFile
     */
    bool             XyCloseFile(XYOS_FILE_HANDLE FileHandle);

    /**
     * @brief 通过受控文件句柄从当前游标位置读取文件数据，并自动推进游标
     *
     * @details
     * 内核首先核验 `FileHandle` 归属权以及句柄在打开时是否申请了 `XYOS_FILE_ACCESS_READ` 权限。
     * 随后从句柄当前的 `CurrentOffset` 字节偏移处开始读取至多 `BytesToRead` 字节到 `Buffer` 中，
     * 读取成功后句柄的 `CurrentOffset` 自动加上实际读取的字节数（`OutBytesRead`），因此连续调用
     * `XyReadFile` 可顺序流式读完整个文件。
     *
     * @param[in]  FileHandle   具有读权限的受控文件句柄。
     * @param[out] Buffer       调用方提供的接收缓冲区，容量必须 `>= BytesToRead`。
     * @param[in]  BytesToRead  期望读取的最大字节数。
     * @param[out] OutBytesRead 可选输出（可传 nullptr）：接收本次实际读取到的字节数。
     *                          当游标已到达文件末尾（EOF）时，函数返回 true 且 `*OutBytesRead == 0`。
     *
     * @return bool 读取操作成功执行返回 true；句柄无读权限、参数非法或底层介质错误返回 false。
     *
     * @warning 不能在持有自旋锁或提升 IRQL 的中断上下文中调用本函数，因为底层 USB/FAT32 I/O 耗时较长。
     *
     * @see XyWriteFile, XySeekFile, XyOpenFile
     */
    bool             XyReadFile(XYOS_FILE_HANDLE FileHandle, void* Buffer, UINT64 BytesToRead, UINT64* OutBytesRead);

    /**
     * @brief 通过受控文件句柄在当前游标处覆写（或尾部追加）数据，并自动推进游标
     *
     * @details
     * 内核首先核验 `FileHandle` 是否属于当前驱动模块，且具有 `XYOS_FILE_ACCESS_WRITE` 或
     * `XYOS_FILE_ACCESS_APPEND` 权限：
     * - **若句柄仅带 `XYOS_FILE_ACCESS_APPEND`（或以追加模式打开）**：内核在每次写入前会强制把写偏移
     *   原子锁定到当前文件末尾（`FCB->FileSize`），实现多句柄无竞争的尾部追加写（非常适合写日志）；
     * - **若句柄带 `XYOS_FILE_ACCESS_WRITE`**：内核直接在句柄当前的 `CurrentOffset` 处调用
     *   `FsMgr::Real_WriteFileAtOffset` 进行原位覆写（不会截断文件后续内容；若写越过原文件末尾则自动扩展簇链并更新文件大小）。
     *
     * 写入完成后，句柄游标自动推进至新写入数据的末尾，且底层 FAT 表与目录项立即同步刷入磁盘。
     *
     * @param[in]  FileHandle      具有写或追加权限的受控文件句柄。
     * @param[in]  Buffer          待写入的源数据缓冲区，长度必须 `>= BytesToWrite`。
     * @param[in]  BytesToWrite    要写入的字节数。
     * @param[out] OutBytesWritten 可选输出（可传 nullptr）：接收实际成功写入磁盘的字节数。
     *
     * @return bool 全部字节成功写入返回 true；句柄只读、无权限或磁盘空间不足返回 false。
     *
     * @see XyReadFile, XySeekFile, XyFlushFile
     */
    bool             XyWriteFile(XYOS_FILE_HANDLE FileHandle, const void* Buffer, UINT64 BytesToWrite, UINT64* OutBytesWritten);

    /**
     * @brief 移动或查询受控文件句柄的读写游标位置（支持相对偏移）
     *
     * @details
     * 对标标准 C 的 `fseek` / Windows 的 `SetFilePointerEx`。允许将句柄游标定位到文件任意字节偏移处，
     * 配合 @ref XyReadFile 与 @ref XyWriteFile 实现随机位置读取与原位局部修改。
     *
     * @param[in]  FileHandle   合法的受控文件句柄。
     * @param[in]  Offset       带符号的 64 位字节偏移量（可正可负）。
     * @param[in]  Origin       游标计算基准点：
     *                          - `XYOS_FILE_SEEK_SET (0)`：从文件开头（字节 0）起算，`Offset` 必须 `>= 0`；
     *                          - `XYOS_FILE_SEEK_CUR (1)`：从当前游标位置（`CurrentOffset`）起算；
     *                          - `XYOS_FILE_SEEK_END (2)`：从当前文件末尾（`FileSize`）起算。
     * @param[out] OutNewOffset 可选输出（可传 nullptr）：接收移动后的新游标绝对字节位置。
     *                          若仅想查询当前游标位置而不移动，可传 `Offset = 0, Origin = XYOS_FILE_SEEK_CUR`。
     *
     * @return bool 游标更新成功返回 true；计算出的目标偏移为负数或句柄无效返回 false。
     *
     * @see XyReadFile, XyWriteFile, XyGetFileSizeByHandle
     */
    bool             XySeekFile(XYOS_FILE_HANDLE FileHandle, INT64 Offset, UINT32 Origin, UINT64* OutNewOffset);

    /**
     * @brief 通过受控文件句柄快速获取当前文件的字节大小
     *
     * @param[in]  FileHandle 合法的受控文件句柄。
     * @param[out] OutSize    接收文件字节大小的 `UINT64` 指针，不可为 nullptr。
     *
     * @return bool 成功返回 true；句柄无效或 `OutSize` 为空返回 false。
     *
     * @see XyGetFileSize, XyQueryFileHandleInfo
     */
    bool             XyGetFileSizeByHandle(XYOS_FILE_HANDLE FileHandle, UINT64* OutSize);

    /**
     * @brief 强制将该文件句柄关联的所有待落盘数据与元数据刷新到物理介质
     *
     * @param[in] FileHandle 合法的受控文件句柄。
     *
     * @return bool 刷盘成功返回 true；句柄无效或底层存储未就绪返回 false。
     *
     * @see XyFsFlush
     */
    bool             XyFlushFile(XYOS_FILE_HANDLE FileHandle);

    /**
     * @brief 查询受控文件句柄的内核态元信息（已授权掩码、共享模式、当前游标、打开引用计数及规范化路径）
     *
     * @param[in]  FileHandle 合法的受控文件句柄。
     * @param[out] OutInfo    接收句柄元信息的 `XYOS_FILE_HANDLE_INFO` 结构体指针，不可为 nullptr。
     *
     * @return bool 查询成功返回 true；句柄无效或不属于本模块返回 false。
     *
     * @see XyOpenFile
     */
    bool             XyQueryFileHandleInfo(XYOS_FILE_HANDLE FileHandle, XYOS_FILE_HANDLE_INFO* OutInfo);

    /**
     * @brief 检查指定路径的文件或目录是否存在
     *
     * @param[in] Path 以 `\` 开头的绝对路径（如 `"\\EFI\\BOOT\\Xy_Os\\XyConfig.ini"`）。
     *
     * @return bool 路径存在且合法返回 true；文件不存在或路径含非法穿越符返回 false。
     *
     * @see XyGetFileSize, XyOpenFile
     */
    bool             XyFileExists(const char* Path);

    /**
     * @brief 按路径查询指定文件的字节大小（无需打开句柄）
     *
     * @param[in]  Path    文件路径。
     * @param[out] OutSize 接收文件大小的 `UINT64` 指针，不可为 nullptr。
     *
     * @return bool 成功返回 true；文件不存在、路径指向目录或参数非法返回 false。
     *
     * @note 若该文件已有活跃句柄正在写入，内核会优先返回 FCB 中的最新实时大小。
     *
     * @see XyGetFileSizeByHandle
     */
    bool             XyGetFileSize(const char* Path, UINT64* OutSize);

    /**
     * @brief 删除指定路径的各类后缀名文件并释放其占用的磁盘簇链
     *
     * @details
     * 内核在执行删除前会进行三项强制审查：
     * 1. **系统受保护资产拦截**：严禁删除 `.efi`/`.sys` 引导与驱动映像、`XyConfig.ini`、`KernelLog.txt` 及 `XyCrashDump.txt`；
     * 2. **活跃句柄锁冲突检查**：若目标文件当前正被任何未关闭的句柄打开，且该句柄未开启 `XYOS_FILE_SHARE_DELETE`，
     *    内核将拒绝删除以防悬空读写；
     * 3. **类型检查**：仅用于删除普通文件；删除空文件夹请调用 @ref XyDeleteDirectory 。
     *
     * @param[in] Path 待删除文件的绝对路径。
     *
     * @return bool 删除成功返回 true；文件不存在、受系统保护或被活跃句柄锁住返回 false。
     *
     * @see XyDeleteDirectory, XyRenameFile
     */
    bool             XyDeleteFile(const char* Path);

    /**
     * @brief 原子重命名或移动文件（支持修改文件名、后缀名或跨目录移动）
     *
     * @details
     * 在裸机 FAT32 模式下，`FsMgr` 会在目标目录创建新的 VFAT 长文件名与 8.3 短文件名目录项，
     * 直接继承原文件的起始簇号（`FirstCluster`）与文件大小，随后清理原目录项 —— 全程无需拷贝文件数据簇，
     * 具有 O(1) 级性能。
     *
     * @param[in] OldPath 原文件完整路径（必须存在，且未被不含 `SHARE_DELETE` 的活跃句柄锁住）。
     * @param[in] NewPath 新文件完整路径（目标父目录必须已存在，且不能覆盖受保护的系统文件）。
     *
     * @return bool 重命名/移动成功返回 true；原文件不存在、受保护或被句柄锁定返回 false。
     *
     * @see XyDeleteFile
     */
    bool             XyRenameFile(const char* OldPath, const char* NewPath);

    /**
     * @brief 创建新文件夹（目录）
     *
     * @details
     * 若目录已存在则直接返回 true（幂等）。在裸机 FAT32 模式下，会自动分配一个新簇清零，
     * 并在其中初始化标准的 `.`（自身目录簇）与 `..`（父目录簇）8.3 目录项。
     *
     * @param[in] DirPath 要创建的目录绝对路径（如 `"\\EFI\\BOOT\\Xy_Os\\Logs"`）。
     *
     * @return bool 创建成功或目录已存在返回 true；父目录不存在或路径非法返回 false。
     *
     * @see XyDeleteDirectory, XyListDirectory
     */
    bool             XyCreateDirectory(const char* DirPath);

    /**
     * @brief 删除指定的空文件夹并回收其目录簇链
     *
     * @details
     * 出于数据安全考量，本接口**仅允许删除空文件夹**（即除 `.` 和 `..` 外不包含任何子文件或子目录）。
     * 同时严禁删除根目录 `\`、`\EFI`、`\EFI\BOOT` 以及 `\EFI\BOOT\Xy_Os` 系统核心目录。
     *
     * @param[in] DirPath 待删除的空文件夹绝对路径。
     *
     * @return bool 成功删除返回 true；目录非空、不存在或属于系统受保护目录返回 false。
     *
     * @see XyCreateDirectory, XyDeleteFile
     */
    bool             XyDeleteDirectory(const char* DirPath);

    /**
     * @brief 遍历指定文件夹下的所有文件与子文件夹列表
     *
     * @details
     * 枚举 `DirPath` 目录下的全部有效目录项（自动跳过 `.`、`..` 与已删除槽位，并自动重组 VFAT 长文件名），
     * 按顺序填入调用方提供的 `OutEntries` 数组。每条 `XYOS_FS_DIR_ENTRY` 包含：
     * - `Name[64]`：ASCII 文件名（含后缀名）；
     * - `FileSize`：文件字节大小（文件夹为 0）；
     * - `IsDirectory`：`1` 表示子文件夹，`0` 表示普通文件；
     * - `Attributes`：FAT 属性位（`0x10` 目录，`0x20` 归档，`0x01` 只读）。
     *
     * @param[in]  DirPath    要遍历的文件夹路径（如 `"\\EFI\\BOOT\\Xy_Os"` 或根目录 `"\\"`）。
     * @param[out] OutEntries 调用方分配的 `XYOS_FS_DIR_ENTRY` 数组缓冲区，不可为 nullptr。
     * @param[in]  MaxEntries `OutEntries` 数组的最大可容纳元素个数（必须 `> 0`）。
     * @param[out] OutCount   接收本次实际枚举填入的条目数量，不可为 nullptr。
     *
     * @return bool 遍历成功返回 true；目录不存在或参数非法返回 false。
     *
     * @par 示例：遍历 `\EFI\BOOT\Xy_Os` 下的所有文件
     * @code
     * XYOS_FS_DIR_ENTRY entries[32];
     * UINT32 count = 0;
     * if (XyListDirectory("\\EFI\\BOOT\\Xy_Os", entries, 32, &count)) {
     *     for (UINT32 i = 0; i < count; ++i) {
     *         XyDbgPrint("  [%a] %a (%llu Bytes)\n",
     *             entries[i].IsDirectory ? "DIR " : "FILE",
     *             entries[i].Name, entries[i].FileSize);
     *     }
     * }
     * @endcode
     *
     * @see XyCreateDirectory, XyDeleteDirectory
     */
    bool             XyListDirectory(const char* DirPath, XYOS_FS_DIR_ENTRY* OutEntries, UINT32 MaxEntries, UINT32* OutCount);

    /**
     * @brief 强制将文件系统的全部待写缓存与内核日志同步刷写到物理磁盘
     *
     * @return bool 同步成功返回 true；文件系统未就绪返回 false。
     *
     * @see XyFlushFile
     */
    bool             XyFsFlush();

    /** @} */

    /**
     * @defgroup IniConfigAPI 双阶段统一 INI 配置文件读写 API
     * @brief 支持在 UEFI 引导阶段与 XyOS 裸机运行阶段无缝读写 INI 配置文件
     * @details
     * 【为什么重构了 MinIni + MinGlue 双模后端】
     *   旧版 `minGlue_Uefi.c` 仅绑定了 UEFI `EFI_FILE_PROTOCOL`，一旦内核执行完 `ExitBootServices`
     *   进入 XyOS 裸机阶段，所有 INI 读写都会因 `gBS` 失效而彻底停摆。
     *   现在 `minGlue_Uefi.c` 内部实现了透明的双模切换引擎（`XY_INI_FILE`）：
     *   - 在 **UEFI 阶段（BackendMode == 1）**：直接走 UEFI `SimpleFileSystem` 协议；
     *   - 在 **XyOS 裸机运行阶段（BackendMode == 2）**：自动通过 `xyoskrnl` 桥接调用 `FsMgr`
     *     读取 FAT32 文件至内存缓冲区解析，并在写入/更新配置项完成关闭时原子写回 FAT32 磁盘。
     *
     * 【权限边界】
     *   任何驱动都可以读取全局 `\EFI\BOOT\Xy_Os\XyConfig.ini` 或读写驱动自己的私有 `.ini` 配置文件；
     *   但只有系统级特权模块（`<= XY_PRIV_SYSTEM`）才被允许修改 `XyConfig.ini`，普通驱动尝试调用
     *   `XyIniPut*` 修改 `XyConfig.ini` 会被 `xyoskrnl` 直接拦截拒绝。
     * @{
     */

    /**
     * @brief 从指定 INI 配置文件中读取字符串配置项
     *
     * @param[in]  Section    节名称（不含方括号，如 `"Network"`；传 nullptr 或 `""` 表示匹配无节名的顶层键）。
     * @param[in]  Key        键名称（不区分大小写，如 `"Ssid"`）。
     * @param[in]  DefValue   当文件、节或键不存在时填入 `Buffer` 的默认字符串（不可为 nullptr，可传 `""`）。
     * @param[out] Buffer     接收结果字符串的缓冲区。
     * @param[in]  BufferSize `Buffer` 的字节容量（含末尾 `'\0'`，必须 `> 0`）。
     * @param[in]  Filename   INI 文件路径（传 nullptr 或 `""` 时默认读取系统主配置 `"\\EFI\\BOOT\\Xy_Os\\XyConfig.ini"`）。
     *
     * @return int 实际写入 `Buffer` 的字符长度（不含结尾 `'\0'`）。
     *
     * @see XyIniPutStr, XyIniGetInt, XyIniGetBool
     */
    int              XyIniGetStr(const char* Section, const char* Key, const char* DefValue, char* Buffer, int BufferSize, const char* Filename);

    /**
     * @brief 从指定 INI 配置文件中读取长整型配置项（支持十进制、负数及 `0x` 十六进制）
     *
     * @param[in] Section  节名称（如 `"Debug"`）。
     * @param[in] Key      键名称（如 `"BaudRate"`）。
     * @param[in] DefValue 当键不存在或为空时返回的默认整数值。
     * @param[in] Filename INI 文件路径（传 nullptr 默认读取 `"\\EFI\\BOOT\\Xy_Os\\XyConfig.ini"`）。
     *
     * @return long 解析出的长整数值；未命中时返回 `DefValue`。
     *
     * @see XyIniPutInt, XyIniGetStr, XyIniGetBool
     */
    long             XyIniGetInt(const char* Section, const char* Key, long DefValue, const char* Filename);

    /**
     * @brief 从指定 INI 配置文件中读取布尔型配置项
     *
     * @details
     * 支持识别 `"1"` / `"true"` / `"yes"` / `"on"`（返回 `1`）以及 `"0"` / `"false"` / `"no"` / `"off"`（返回 `0`），
     * 不区分大小写。
     *
     * @param[in] Section  节名称。
     * @param[in] Key      键名称。
     * @param[in] DefValue 键不存在时返回的默认布尔值（`0` 或 `1`）。
     * @param[in] Filename INI 文件路径（传 nullptr 默认读取 `"\\EFI\\BOOT\\Xy_Os\\XyConfig.ini"`）。
     *
     * @return int 命中真值返回 `1`，命中假值返回 `0`，未命中返回 `DefValue`。
     *
     * @see XyIniPutBool, XyIniGetInt
     */
    int              XyIniGetBool(const char* Section, const char* Key, int DefValue, const char* Filename);

    /**
     * @brief 向指定 INI 配置文件写入、更新或删除字符串配置项（支持 UEFI 与 XyOS 裸机运行期双阶段落盘）
     *
     * @details
     * - 若目标 INI 文件尚不存在，会自动创建该文件并写入 `[Section]` 与 `Key=Value`；
     * - 若 `Key` 已存在，则原位更新其值并保持文件其余注释与节结构完整；
     * - 若 `Value` 传入 `nullptr`，则从该 `Section` 中删除该 `Key`；若 `Key` 与 `Value` 均传 `nullptr`，则删除整个 `Section`。
     *
     * @param[in] Section  节名称（不含方括号）。
     * @param[in] Key      键名称（传 nullptr 可删除整个 Section）。
     * @param[in] Value    要写入的字符串值（传 nullptr 可删除指定 Key）。
     * @param[in] Filename 目标 INI 文件路径（如 `"\\EFI\\BOOT\\Xy_Os\\MyDriver.ini"`）。
     *
     * @return bool 写入并同步落盘成功返回 true；权限不足（如普通驱动试图改写 `XyConfig.ini`）或被独占句柄锁住返回 false。
     *
     * @see XyIniGetStr, XyIniPutInt, XyIniPutBool
     */
    bool             XyIniPutStr(const char* Section, const char* Key, const char* Value, const char* Filename);

    /**
     * @brief 向指定 INI 配置文件写入或更新长整型配置项（支持 UEFI 与 XyOS 裸机运行期双阶段落盘）
     *
     * @param[in] Section  节名称。
     * @param[in] Key      键名称。
     * @param[in] Value    要写入的十进制长整数值。
     * @param[in] Filename 目标 INI 文件路径。
     *
     * @return bool 写入并落盘成功返回 true；权限被拒或 I/O 失败返回 false。
     *
     * @see XyIniGetInt, XyIniPutStr
     */
    bool             XyIniPutInt(const char* Section, const char* Key, long Value, const char* Filename);

    /**
     * @brief 向指定 INI 配置文件写入或更新布尔型配置项（写入 `"1"` 或 `"0"`，支持双阶段落盘）
     *
     * @param[in] Section  节名称。
     * @param[in] Key      键名称。
     * @param[in] Value    布尔值（非 0 写入 `"1"`，`0` 写入 `"0"`）。
     * @param[in] Filename 目标 INI 文件路径。
     *
     * @return bool 写入并落盘成功返回 true；权限被拒或 I/O 失败返回 false。
     *
     * @see XyIniGetBool, XyIniPutInt
     */
    bool             XyIniPutBool(const char* Section, const char* Key, int Value, const char* Filename);

    /**
     * @brief 检查指定 INI 配置文件中是否存在某个 `[Section]` 下的 `Key`
     *
     * @param[in] Section  节名称。
     * @param[in] Key      键名称。
     * @param[in] Filename INI 文件路径（传 nullptr 默认检查 `"\\EFI\\BOOT\\Xy_Os\\XyConfig.ini"`）。
     *
     * @return bool 该键值存在返回 true；不存在返回 false。
     *
     * @see XyIniGetStr
     */
    bool             XyIniHasKey(const char* Section, const char* Key, const char* Filename);

    /** @} */

    /**
     * @defgroup XhciUsbAPI 裸机 xHCI 状态查询与非系统盘 USB 外设传输 API
     * @brief 供第三方 USB 外设驱动（如 USB Wi-Fi 6 无线网卡、USB 有线网卡、自定义 Dongle）枚举设备并收发控制/批量传输包
     * @details
     * 【为什么公开 USB 外设传输接口，同时严禁触碰系统 U 盘】
     *   XyOS 的 `XhciMgr` 在接管 `HostExclusive` 独占 xHCI 控制器后，会枚举该控制器 Root Hub
     *   所有端口上的全部 USB 设备（包括作为系统盘的 USB 大容量存储 U 盘，以及插在同一控制器其他端口上的
     *   USB 无线网卡如 AIC8800D80、USB 蓝牙、加密狗等）。
     *
     *   为了让第三方开发者能够编写独立的 USB 外设驱动（例如 USB Wi-Fi 6 驱动模块），`xyoskrnl`
     *   导出了设备枚举与 `ControlTransfer` / `BulkTransfer` 接口，同时在内核代理层（`proxy_fs.cpp`）
     *   设立了**绝对安全红线**：
     *   - **严禁导出裸扇区读写**：`ReadSectors` / `WriteSectors` 属于 `XY_PRIV_SYSTEM` 内部专用接口，
     *     绝不向 `XyDDK` 导出；
     *   - **系统盘 Slot 硬件隔离**：当普通驱动（`XY_PRIV_NORMAL`）调用 @ref XyXhciControlTransfer 或
     *     @ref XyXhciBulkTransfer 时，若传入的 `SlotId` 等于当前系统 U 盘的 `ActiveStorageSlotId`，
     *     `xyoskrnl` 会立即拦截并拒绝执行，防止第三方驱动打乱系统盘的 BOT/SCSI 状态机。
     * @{
     */

    /**
     * @brief 查询裸机独占 xHCI 主机控制器是否已完成 Post-Exit 初始化并处于运行态
     *
     * @return bool 控制器已就绪（`USBCMD.RS == 1` 且 `HCH == 0`）返回 true；否则返回 false。
     *
     * @see XyXhciGetControllerInfo
     */
    bool             XyXhciIsControllerReady();

    /**
     * @brief 获取独占 xHCI 主机控制器的硬件拓扑与运行状态画像
     *
     * @param[out] OutInfo 指向调用方分配的 `XYOS_XHCI_CONTROLLER_INFO` 结构体，不可为 nullptr。
     *                     包含控制器的 PCIe BDF、VID/DID、BAR0 物理基址、最大槽位数、最大端口数、
     *                     当前已枚举的 USB 设备数量以及当前系统盘占用的 `ActiveStorageSlotId`。
     *
     * @return bool 成功返回 true；控制器未就绪或 `OutInfo` 为空返回 false。
     *
     * @see XyXhciIsControllerReady, XyXhciGetUsbDeviceCount
     */
    bool             XyXhciGetControllerInfo(XYOS_XHCI_CONTROLLER_INFO* OutInfo);

    /**
     * @brief 获取当前独占 xHCI 控制器下已成功枚举激活的 USB 物理设备总数
     *
     * @return UINT32 已枚举的 USB 设备数量（合法遍历索引为 `0 .. Count - 1`）。
     *
     * @see XyXhciGetUsbDeviceInfo
     */
    UINT32           XyXhciGetUsbDeviceCount();

    /**
     * @brief 按索引（`0 .. XyXhciGetUsbDeviceCount() - 1`）获取单个已枚举 USB 设备的完整描述符画像
     *
     * @details
     * 编写第三方 USB 网卡或外设驱动时，标准设备发现流程是：先调 @ref XyXhciGetUsbDeviceCount ，
     * 再循环调用本函数比对 `OutInfo->VendorId` 与 `OutInfo->ProductId`（例如 AIC8800D80 的
     * `0xA69C:0x8D80` 固件加载态或 `0xA69C:0x8D81` 工作态），匹配成功后记录其 `OutInfo->SlotId`
     * 以及 `BulkInEpAddr` / `BulkOutEpAddr`，即可用于后续数据传输。
     *
     * @param[in]  Index   设备逻辑索引，`0 <= Index < XyXhciGetUsbDeviceCount()`。
     * @param[out] OutInfo 接收设备描述符、速率、SlotId、接口类及端点地址的 `XYOS_USB_DEVICE_INFO` 指针。
     *
     * @return bool 成功返回 true；索引越界或 `OutInfo` 为空返回 false。
     *
     * @par 示例：扫描查找 AIC8800D80 USB Wi-Fi 6 网卡
     * @code
     * UINT32 devCount = XyXhciGetUsbDeviceCount();
     * for (UINT32 i = 0; i < devCount; ++i) {
     *     XYOS_USB_DEVICE_INFO info = {0};
     *     if (XyXhciGetUsbDeviceInfo(i, &info)) {
     *         if (info.VendorId == 0xA69C && (info.ProductId == 0x8D80 || info.ProductId == 0x8D81)) {
     *             XyDbgPrint("发现 AIC8800D80 无线网卡: Slot=%u, Port=%u, Product=%a\n",
     *                 info.SlotId, info.RootHubPort, info.Product);
     *         }
     *     }
     * }
     * @endcode
     *
     * @see XyXhciGetUsbDeviceCount, XyXhciControlTransfer, XyXhciBulkTransfer
     */
    bool             XyXhciGetUsbDeviceInfo(UINT32 Index, XYOS_USB_DEVICE_INFO* OutInfo);

    /**
     * @brief 查询连接在独占 xHCI 控制器上的系统 U 盘（Mass Storage BOT/SCSI）是否已握手就绪
     *
     * @return bool 系统 U 盘就绪返回 true；未插入或未完成 SCSI 初始化返回 false。
     *
     * @see XyXhciGetStorageInfo
     */
    bool             XyXhciIsMassStorageReady();

    /**
     * @brief 获取当前就绪系统 U 盘的几何容量参数与厂商/产品标识信息（只读查询）
     *
     * @param[out] OutInfo 接收 U 盘参数（扇区大小 `BlockSize`、总扇区数 `TotalBlocks`、厂商与产品名）的
     *                     `XYOS_XHCI_STORAGE_INFO` 指针，不可为 nullptr。
     *
     * @return bool 成功返回 true；U 盘未就绪或 `OutInfo` 为空返回 false。
     *
     * @see XyXhciIsMassStorageReady
     */
    bool             XyXhciGetStorageInfo(XYOS_XHCI_STORAGE_INFO* OutInfo);

    /**
     * @brief 对指定 `SlotId` 的非系统盘 USB 外设发起标准 EP0 控制传输（Control Transfer）
     *
     * @details
     * 由 `XhciMgr` 自动构建 Setup Stage TRB -> Data Stage TRB (可选) -> Status Stage TRB 并敲响
     * EP0 Doorbell 等待传输完成事件。可用于读取自定义描述符、发送厂商私有寄存器控制命令或切换接口配置。
     *
     * @param[in]     SlotId        目标 USB 设备的 xHCI Slot ID（从 @ref XyXhciGetUsbDeviceInfo 获取）。
     * @param[in]     BmRequestType 请求特征位图（方向 Bit7 + 类型 Bits6:5 + 接收者 Bits4:0）。
     * @param[in]     BRequest      请求代码（如 `0x06` GET_DESCRIPTOR，`0x09` SET_CONFIGURATION，或厂商私有命令）。
     * @param[in]     WValue        16 位请求参数值 `wValue`。
     * @param[in]     WIndex        16 位索引或接口/端点号 `wIndex`。
     * @param[in,out] DataBuffer    数据阶段缓冲区指针（无数据阶段时传 nullptr，最大支持 64KB）。
     * @param[in]     DataLength    数据阶段字节长度（无数据阶段时传 `0`）。
     * @param[in]     DirectionIn   数据方向：`true` 为 Device-to-Host（读入 `DataBuffer`），`false` 为 Host-to-Device（写出）。
     *
     * @return bool 控制传输圆满完成（`COMP_SUCCESS` 或 `COMP_SHORT_PACKET`）返回 true；
     *              超时、STALL 或试图访问受保护的系统 U 盘 `ActiveStorageSlotId` 返回 false。
     *
     * @warning 普通驱动严禁对 `ActiveStorageSlotId`（系统 U 盘所在槽位）发起控制传输，内核会直接拦截并返回 false。
     *
     * @see XyXhciBulkTransfer, XyXhciGetUsbDeviceInfo
     */
    bool             XyXhciControlTransfer(UINT8 SlotId, UINT8 BmRequestType, UINT8 BRequest, UINT16 WValue, UINT16 WIndex, void* DataBuffer, UINT16 DataLength, bool DirectionIn);

    /**
     * @brief 对指定 `SlotId` 的非系统盘 USB 外设发起 Bulk IN / Bulk OUT 批量传输（Bulk Transfer）
     *
     * @details
     * 供 USB 无线网卡（如 AIC8800D80 固件分块下发、RWNX 命令与 802.11/Ethernet 数据帧收发）或高速外设使用。
     * 底层 `XhciMgr` 通过预映射的 64KB UC DMA 弹跳缓冲区按块分片提交 Normal TRB，无需调用方手动处理物理页对齐或缓存刷新。
     *
     * @param[in]     SlotId         目标 USB 设备的 xHCI Slot ID（不可为系统 U 盘的 `ActiveStorageSlotId`）。
     * @param[in]     DirectionIn    传输方向：`true` 走 Bulk IN 端点从设备读取数据；`false` 走 Bulk OUT 端点向设备发送数据。
     * @param[in,out] DataBuffer     收发数据缓冲区指针，不可为 nullptr。
     * @param[in]     TransferLength 要传输的字节总数（必须 `> 0`，超长时内部自动按 64KB 分片）。
     * @param[in]     TimeoutMs      单次传输等待超时时间（毫秒，传 `0` 时默认使用 `3000` ms）。
     *
     * @return bool 传输成功返回 true；端点未配置、超时、硬件 STALL 或权限被拒返回 false。
     *
     * @warning 普通驱动严禁对 `ActiveStorageSlotId`（系统盘）调用本函数，内核 `Proxy_XhciBulkTransfer` 会直接拦截。
     *
     * @see XyXhciControlTransfer, XyXhciGetUsbDeviceInfo
     */
    bool             XyXhciBulkTransfer(UINT8 SlotId, bool DirectionIn, void* DataBuffer, UINT32 TransferLength, UINT32 TimeoutMs);

    /** @} */

    /* ========================================================================
     * [ 板块 8.8 ] 内核网络协议栈 (Wi-Fi 6 动态扫描/配置持久化 + IPv4/IPv6 + TCP/UDP/ICMP) 与事件驱动 Socket API
     * ====================================================================== */

    /**
     * @defgroup NetSocketAPI 内核网络协议栈、Wi-Fi 6 动态配网与事件驱动受控 Socket 通信 API
     * @brief 由主内核 `xyoskrnl` (`proxy_net`) 统一审查统管的 Wi-Fi 6 (2.4G/5G) 动态扫描配网、双栈 (IPv4/IPv6) TCP/UDP/ICMP 协议栈与事件驱动受控 Socket 接口
     * @details
     * 【架构设计与安全规范】
     * 1. **Wi-Fi 配置与内核核心配置彻底解耦 (`\EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini`)**：
     *    - 主内核配置文件 `\EFI\BOOT\Xy_Os\XyConfig.ini` 严禁第三方驱动修改；
     *    - 所有 Wi-Fi 热点名称、密码与自动连接偏好统一持久保存在专属目录 `\EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini` 中；
     *    - 系统开机时自动检查 `\EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini`：若已有上次连接成功并保存的配置（或預設 `[DefaultWifi]` 开启），
     *      内核在启动或网卡热插拔就绪时自动派生 256-bit WPA2-PSK `PMK` 并连接互联网；若无保存配置，则默认保持未连接待命状态；
     * 2. **支持第三方驱动自主扫描 Wi-Fi 列表、自主配网并持久保存 (`XyWifiScan` / `XyWifiConnectEx`)**：
     *    - 驱动可调用 @ref XyWifiScan 获取当前周边可用 Wi-Fi 列表，清晰获知每个热点的名称 (`Ssid`)、频段 (`2.4GHz` 或 `5GHz`)、
     *      信号强度 (`RssiDbm` 与 `0~100%` 百分比 `SignalQuality`)、加密类型以及是否已保存密码 (`IsSavedProfile`)；
     *    - 驱动可调用 @ref XyWifiConnectEx 传入热点名称、密码及 `SaveProfileOnSuccess = true`，连接成功后自动从路由器获取
     *      本地 IPv4、公网 IPv4、本地 IPv6 (`fe80::/64`) 与全球公网 IPv6 (`2408:.../64`)，并持久保存到 `WifiProfiles.ini`，下次开机自动重连；
     * 3. **支持一键查询局域网/公网连通状态 (`XyNetGetConnectivityState`)**：
     *    - 驱动可随时调用 @ref XyNetGetConnectivityState 检查 `XYOS_NET_CONN_LAN_IPV4`（局域网就绪）或 `XYOS_NET_CONN_WAN_IPV4` / `WAN_IPV6`（公网互联网就绪）；
     * 4. **支持事件驱动 Socket 异步回调 (`XySocketRegisterCallback`) 与同步收发**：
     *    - 驱动监听 TCP/UDP 端口时，可通过 @ref XySocketRegisterCallback 注册回调函数：当有新连接到达 (`XYOS_SOCK_EVT_ACCEPT`) 时，
     *      内核自动激活回调函数并将新签发的客户端 `AcceptedSocket` 句柄传给驱动；当收到数据包 (`XYOS_SOCK_EVT_RX_DATA`) 时，
     *      内核自动将对端地址、数据缓冲区与长度传给回调，且回调执行在无锁安全上下文中，可在回调内直接调用 @ref XySocketSend 回包！
     * @{
     */

    /**
     * @brief 查询内核双栈网络协议栈 (IPv4/IPv6 + TCP/UDP/ICMP + Socket) 是否已初始化就绪
     * @return bool 协议栈已就绪返回 true；否则返回 false。
     */
    bool               XyNetIsReady();

    /**
     * @brief 获取内核网络协议栈、AIC8800D80 Wi-Fi 6 网卡端点、2.4G/5G 频段、信号质量及本地/公网 IPv4+IPv6 地址状态画像
     * @param[out] OutStatus 接收网络与无线网卡完整状态的 `XYOS_NET_STATUS_INFO` 结构体指针。
     * @return bool 成功返回 true；参数为空返回 false。
     */
    bool               XyNetGetStatus(XYOS_NET_STATUS_INFO* OutStatus);

    /**
     * @brief 查询当前网络连通状态位掩码（立判当前是未连接、已连路由器局域网，还是已连公网互联网）
     * @param[out] OutConnectivityFlags 接收连通状态掩码（`XYOS_NET_CONN_LAN_IPV4` 局域网 / `XYOS_NET_CONN_WAN_IPV4` 公网 IPv4 / `XYOS_NET_CONN_WAN_IPV6` 公网 IPv6）。
     * @return bool 查询成功返回 true；参数为空返回 false。
     *
     * @par 示例：驱动检查当前是否已连接到公网或局域网
     * @code
     * UINT32 connFlags = 0;
     * if (XyNetGetConnectivityState(&connFlags)) {
     *     if (connFlags & XYOS_NET_CONN_WAN_IPV4) {
     *         XyDbgPrint("当前已连接公网互联网 (WAN IPv4/IPv6 就绪)！\n");
     *     } else if (connFlags & XYOS_NET_CONN_LAN_IPV4) {
     *         XyDbgPrint("当前已连接路由器局域网 (LAN IPv4 就绪)！\n");
     *     }
     * }
     * @endcode
     */
    bool               XyNetGetConnectivityState(UINT32* OutConnectivityFlags);

    /**
     * @brief 扫描周边可用的 2.4GHz / 5GHz Wi-Fi 无线热点列表
     * @param[out] OutApList 调用方分配的 `XYOS_WIFI_AP_INFO` 数组缓冲区（返回每个热点的 `Ssid`、`Band` 1=2.4G/2=5G、`SignalQuality` 0~100%、`RssiDbm`、`IsSavedProfile` 等）。
     * @param[in]  MaxCount  `OutApList` 数组可容纳的最大热点条目数。
     * @param[out] OutCount  输出实际扫描发现并填入的热点数量。
     * @return bool 扫描成功返回 true；参数非法返回 false。
     */
    bool               XyWifiScan(XYOS_WIFI_AP_INFO* OutApList, UINT32 MaxCount, UINT32* OutCount);

    /**
     * @brief 动态连接指定 Wi-Fi 热点，获取本地/公网 IPv4 与 IPv6 地址，并可选持久化保存至 `\EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini`
     * @param[in] Ssid                 目标 Wi-Fi 热点名称（如 `"小坤"` 或 `"小坤_5G"`；若传 nullptr 则尝试自动连接 `WifiProfiles.ini` 中已保存的热点）。
     * @param[in] KeyPassphrase        WPA2/WPA3 密码（若该热点此前已保存过密码，可传 nullptr 自动读取已保存密码）。
     * @param[in] SaveProfileOnSuccess 连接成功后是否将该 Wi-Fi 名称与密码持久保存到 `\EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini`（传 `true` 则下次开机系统自动连接）。
     * @param[in] TimeoutMs            连接与 DHCP 握手超时时间（毫秒，传 0 默认 3000ms）。
     * @return bool 连接成功并获取 IP 返回 true；失败返回 false。
     */
    bool               XyWifiConnectEx(const char* Ssid, const char* KeyPassphrase, bool SaveProfileOnSuccess, UINT32 TimeoutMs);

    /**
     * @brief 连接指定 SSID 与密码的 Wi-Fi 网络（若传 nullptr 则自动读取 `\EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini` 中保存的配置；传入非空 SSID 时默认持久化保存）
     * @param[in] Ssid          目标 Wi-Fi 名称（传 nullptr 自动读取已保存配置）。
     * @param[in] KeyPassphrase 目标 Wi-Fi WPA2-PSK 密码（传 nullptr 自动读取已保存密码）。
     * @return bool 成功派生 WPA2-PSK PMK 并完成无线连接返回 true。
     */
    bool               XyNetConnectWifi(const char* Ssid, const char* KeyPassphrase);

    /**
     * @brief 断开当前 Wi-Fi 无线连接
     * @return bool 成功返回 true。
     */
    bool               XyNetDisconnectWifi();

    /**
     * @brief 从 `\EFI\BOOT\Xy_Os\wifi\WifiProfiles.ini` 中删除指定已保存的 Wi-Fi 热点配置
     * @param[in] Ssid 要移除持久化配置的 Wi-Fi 名称。
     * @return bool 删除成功返回 true。
     */
    bool               XyWifiDeleteProfile(const char* Ssid);

    /**
     * @brief 配置本机 IPv4 地址、子网掩码、默认网关与首选 DNS（主机字节序，可用 `XYOS_IPV4_MAKE(a,b,c,d)` 构造）
     * @param[in] LocalIp  本机 IPv4 地址（如 `XYOS_IPV4_MAKE(192,168,1,188)`）。
     * @param[in] Netmask  子网掩码（如 `XYOS_IPV4_MAKE(255,255,255,0)`）。
     * @param[in] Gateway  默认网关（如 `XYOS_IPV4_MAKE(192,168,1,1)`）。
     * @param[in] Dns      首选 DNS（如 `XYOS_IPV4_MAKE(223,5,5,5)`）。
     * @param[in] UseDhcp  是否开启 DHCP 自动获取。
     * @return bool 配置成功返回 true。
     */
    bool               XyNetConfigureIpv4(UINT32 LocalIp, UINT32 Netmask, UINT32 Gateway, UINT32 Dns, bool UseDhcp);

    /**
     * @brief 向目标 IPv4 地址发送 ICMPv4 Echo Request (Ping) 并等待 Echo Reply，返回微秒级往返时延
     * @param[in]  TargetIp  目标 IPv4 地址（主机字节序，如 `XYOS_IPV4_MAKE(192,168,1,1)` 或 `XYOS_IPV4_LOOPBACK`）。
     * @param[in]  TimeoutMs 超时等待时间（毫秒，传 0 默认 1000ms）。
     * @param[out] OutRttUs  可选输出：往返时延（微秒）。
     * @return bool 收到 ICMP Echo Reply 返回 true；超时返回 false。
     */
    bool               XyNetPingIpv4(UINT32 TargetIp, UINT32 TimeoutMs, UINT32* OutRttUs);

    /**
     * @brief 轮询网卡硬件 RX 队列并推进 ARP/IPv4/IPv6/ICMP/UDP/TCP 协议栈状态机与异步 Socket 回调
     * @param[in] MaxPackets 单次最大处理包数预算（如 8）。
     * @return bool 协议栈运行正常返回 true。
     */
    bool               XyNetPollRx(UINT32 MaxPackets);

    /**
     * @brief 向主内核申请创建受控 Socket 句柄（支持 IPv4 `XYOS_AF_INET` / IPv6 `XYOS_AF_INET6` 与 TCP `XYOS_SOCK_STREAM` / UDP `XYOS_SOCK_DGRAM`）
     * @param[in] Domain   地址族：`XYOS_AF_INET` (2) 或 `XYOS_AF_INET6` (23)。
     * @param[in] Type     套接字类型：`XYOS_SOCK_STREAM` (1, TCP)、`XYOS_SOCK_DGRAM` (2, UDP) 或 `XYOS_SOCK_RAW` (3, ICMP)。
     * @param[in] Protocol 协议号：`XYOS_IPPROTO_TCP` (6)、`XYOS_IPPROTO_UDP` (17) 或传 `0` 自动匹配。
     * @return XYOS_SOCKET_HANDLE 成功返回非 0 的受控 Socket 句柄；失败返回 `XYOS_INVALID_SOCKET_HANDLE` (0)。
     */
    XYOS_SOCKET_HANDLE XySocketCreate(UINT32 Domain, UINT32 Type, UINT32 Protocol);

    /**
     * @brief 关闭并释放受控 Socket 句柄（若为已连接 TCP Socket 则自动发送 `FIN+ACK`）
     * @param[in] SocketHandle 由 @ref XySocketCreate 或 @ref XySocketAccept 签发的受控 Socket 句柄。
     * @return bool 成功关闭返回 true；句柄无效或不属于本模块返回 false。
     */
    bool               XySocketClose(XYOS_SOCKET_HANDLE SocketHandle);

    /**
     * @brief 将受控 Socket 绑定至本地 IPv4/IPv6 地址与端口
     * @param[in] SocketHandle 目标 Socket 句柄。
     * @param[in] LocalAddr    本地绑定地址与端口（`LocalAddr->Port` 传 0 时由内核自动分配临时端口）。
     * @return bool 绑定成功返回 true；端口冲突或句柄无效返回 false。
     */
    bool               XySocketBind(XYOS_SOCKET_HANDLE SocketHandle, const XYOS_SOCKADDR* LocalAddr);

    /**
     * @brief 发起远端连接（TCP Socket 自动完成 `SYN -> SYN+ACK -> ACK` 三次握手；UDP Socket 绑定默认远端目标；连接成功时若注册了回调则触发 `XYOS_SOCK_EVT_CONNECTED`）
     * @param[in] SocketHandle 目标 Socket 句柄。
     * @param[in] RemoteAddr   远端服务器地址与端口。
     * @param[in] TimeoutMs    握手超时等待毫秒数（传 0 默认 1000ms）。
     * @return bool 连接建立成功返回 true；超时、被拒或句柄无效返回 false。
     */
    bool               XySocketConnect(XYOS_SOCKET_HANDLE SocketHandle, const XYOS_SOCKADDR* RemoteAddr, UINT32 TimeoutMs);

    /**
     * @brief 将 TCP Socket 置于服务端监听状态 (`TCP_STATE_LISTEN`)
     * @param[in] SocketHandle 已绑定本地端口的 TCP Socket 句柄。
     * @param[in] Backlog      最大等待连接队列长度（如 8）。
     * @return bool 成功进入监听状态返回 true。
     */
    bool               XySocketListen(XYOS_SOCKET_HANDLE SocketHandle, UINT32 Backlog);

    /**
     * @brief 从监听状态的 TCP Socket 接受客户端连接，签发并返回新的已连接客户端 Socket 句柄
     * @param[in]  ListenSocket 处于 `LISTEN` 状态的服务器 Socket 句柄。
     * @param[out] OutPeerAddr  可选输出：接收客户端源 IP 与源端口的 `XYOS_SOCKADDR` 指针。
     * @param[in]  TimeoutMs    等待超时毫秒数（传 0 为非阻塞立即检查）。
     * @return XYOS_SOCKET_HANDLE 成功返回新签发的已连接 Socket 句柄；超时或无连接返回 `XYOS_INVALID_SOCKET_HANDLE` (0)。
     */
    XYOS_SOCKET_HANDLE XySocketAccept(XYOS_SOCKET_HANDLE ListenSocket, XYOS_SOCKADDR* OutPeerAddr, UINT32 TimeoutMs);

    /**
     * @brief 为受控 Socket 注册事件驱动异步回调函数（监听端口收到新连接 `XYOS_SOCK_EVT_ACCEPT`、收到数据包 `XYOS_SOCK_EVT_RX_DATA` 或连接关闭时自动触发）
     *
     * @details
     * - 当在处于 `LISTEN` 状态的 TCP Socket 上注册回调后：一旦有客户端连入完成三次握手，内核自动签发子 Socket 句柄并激活回调，
     *   将新句柄通过 `AcceptedSocket` 参数传给驱动（且该子 Socket 默认自动继承同一回调函数，后续客户端发来数据时直接触发 `XYOS_SOCK_EVT_RX_DATA`）；
     * - 当在 TCP 或 UDP Socket 上收到数据包时：内核自动将数据存入接收缓冲，并激活回调，直接传入发送方地址 `PeerAddr`、数据指针 `DataBuffer` 与字节长度 `DataLength`；
     * - 回调函数在主内核释放网络自旋锁后的安全上下文中调用，因此驱动可以在回调函数内部直接调用 @ref XySocketSend / @ref XySocketSendTo 实时回包！
     *
     * @param[in] SocketHandle 目标受控 Socket 句柄（监听 Socket、客户端 Socket 或 UDP Socket）。
     * @param[in] Callback     事件回调函数指针（传 `nullptr` 可注销回调）。
     * @param[in] UserContext  驱动自定义上下文指针，原样透传给回调函数。
     * @return bool 注册成功返回 true；句柄无效返回 false。
     */
    bool               XySocketRegisterCallback(XYOS_SOCKET_HANDLE SocketHandle, XYOS_SOCKET_CALLBACK Callback, void* UserContext);

    /**
     * @brief 通过已连接的 Socket 发送数据（TCP 自动分段封装 `PSH+ACK`，UDP 发送至已连接远端）
     * @param[in]  SocketHandle 已连接的受控 Socket 句柄。
     * @param[in]  Buffer       待发送数据缓冲区指针。
     * @param[in]  Length       待发送字节数。
     * @param[in]  Flags        发送标志位（默认传 `0`）。
     * @param[out] OutBytesSent 可选输出：实际发送字节数。
     * @return bool 发送成功返回 true；未连接或句柄无效返回 false。
     */
    bool               XySocketSend(XYOS_SOCKET_HANDLE SocketHandle, const void* Buffer, UINT32 Length, UINT32 Flags, UINT32* OutBytesSent);

    /**
     * @brief 向指定目标地址发送数据报（适用于无连接 UDP `XYOS_SOCK_DGRAM` 或 `XYOS_SOCK_RAW`）
     * @param[in]  SocketHandle 受控 Socket 句柄。
     * @param[in]  Buffer       待发送数据缓冲区指针。
     * @param[in]  Length       待发送字节数（单包最大 1440 字节）。
     * @param[in]  Flags        发送标志位（默认传 `0`）。
     * @param[in]  DestAddr     目标 IPv4/IPv6 地址与端口。
     * @param[out] OutBytesSent 可选输出：实际发送字节数。
     * @return bool 发送成功返回 true。
     */
    bool               XySocketSendTo(XYOS_SOCKET_HANDLE SocketHandle, const void* Buffer, UINT32 Length, UINT32 Flags, const XYOS_SOCKADDR* DestAddr, UINT32* OutBytesSent);

    /**
     * @brief 从受控 Socket 接收缓冲区读取数据（支持超时等待、`XYOS_MSG_DONTWAIT` 非阻塞模式与 `XYOS_MSG_PEEK` 窥视模式）
     * @param[in]  SocketHandle     受控 Socket 句柄。
     * @param[out] Buffer           接收数据缓冲区指针。
     * @param[in]  MaxLength        缓冲区最大容量（字节）。
     * @param[in]  Flags            接收标志位（`0`、`XYOS_MSG_DONTWAIT` 或 `XYOS_MSG_PEEK`）。
     * @param[in]  TimeoutMs        等待超时毫秒数（传 0 为立即返回）。
     * @param[out] OutBytesReceived 可选输出：实际读取到的字节数。
     * @return bool 成功读取到至少 1 字节数据返回 true；超时无数据或句柄无效返回 false。
     */
    bool               XySocketRecv(XYOS_SOCKET_HANDLE SocketHandle, void* Buffer, UINT32 MaxLength, UINT32 Flags, UINT32 TimeoutMs, UINT32* OutBytesReceived);

    /**
     * @brief 从受控 Socket 接收数据报并返回发送方源地址（适用于 UDP Server / Client）
     * @param[in]  SocketHandle     受控 Socket 句柄。
     * @param[out] Buffer           接收数据缓冲区指针。
     * @param[in]  MaxLength        缓冲区最大容量（字节）。
     * @param[in]  Flags            接收标志位（`0`、`XYOS_MSG_DONTWAIT` 或 `XYOS_MSG_PEEK`）。
     * @param[out] OutSrcAddr       可选输出：发送方源 IP 与源端口。
     * @param[in]  TimeoutMs        等待超时毫秒数。
     * @param[out] OutBytesReceived 可选输出：实际读取到的字节数。
     * @return bool 成功读取到数据返回 true；超时或句柄无效返回 false。
     */
    bool               XySocketRecvFrom(XYOS_SOCKET_HANDLE SocketHandle, void* Buffer, UINT32 MaxLength, UINT32 Flags, XYOS_SOCKADDR* OutSrcAddr, UINT32 TimeoutMs, UINT32* OutBytesReceived);

    // HTTP / HTTPS (XyMbedTLS TLS 1.2/1.3) 客户端接口
    bool               XyHttpIsReady();
    bool               XyHttpRequest(const XYOS_HTTP_REQUEST* Req, XYOS_HTTP_RESPONSE* OutResp);
    bool               XyHttpGet(const CHAR8* Url, void* OutBodyBuf, UINT32 MaxBufSize, UINT32* OutBodyLen, UINT32* OutStatusCode);
    bool               XyHttpPostJson(const CHAR8* Url, const CHAR8* CustomHeaders, const CHAR8* JsonBody, void* OutRespBuf, UINT32 MaxBufSize, UINT32* OutRespLen, UINT32* OutStatusCode);
    bool               XyHttpDownloadFile(const CHAR8* Url, const CHAR8* SaveFsPath, UINT32* OutBytesSaved, UINT32* OutStatusCode);

    // 分级调试日志、内核定时器与多核拓扑查询接口
    void               XyDbgPrintEx(UINT32 Level, const char* Format, ...);
    UINT32             XyRegisterTimer(XYOS_TIMER_CALLBACK Callback, void* Context, UINT32 PeriodMs, bool IsPeriodic);
    bool               XyCancelTimer(UINT32 TimerId);
    UINT32             XyGetCurrentApicId();
    UINT32             XyGetTotalCoreCount();
    UINT32             XyGetHostCoreCount();
    UINT32             XyGetGuestCoreCount();

    // 设备归属声明、受限 Post-Exit 回调、统一 BugCheck 与日志阈值查询
    bool               XyGetDeviceList(XYOS_PCI_DEVICE_INFO* Buffer, UINT32 BufferCapacity, UINT32* OutCount);
    bool               XySetDeviceOwner(UINT16 Bus, UINT16 Dev, UINT16 Func, XyDeviceOwner Owner);
    XYOS_STATUS        XyRegisterPostExitCallback(XYOS_EBS_CALLBACK Callback, void* Context, UINT32 Altitude);
    void               XyKeBugCheck(UINT32 Code, const char* Format, ...);
    void               XyKeBugCheckEx(UINT32 Code, UINT64 Param1, UINT64 Param2, UINT64 Param3, UINT64 Param4, const char* Format, ...);
    XYOS_STATUS        XyRegisterBugCheckCallback(XYOS_BUGCHECK_CALLBACK Callback, void* Context, UINT32 Altitude);
    UINT32             XyGetKernelLogLevel();

    /** @} */


#ifdef __cplusplus
}
#endif // extern "C"


/* =========================================================================
 * [ 板块 9 ] C++ 高阶封装
 * ========================================================================= */

#ifdef __cplusplus

/**
 * @defgroup VmiHighLevel VMI 高阶封装（免手动取 CR3）
 * @brief 把"EPROCESS -> CR3 -> 读写"这三步压成一次调用
 * @details
 * 【为什么不直接用裸接口】
 *   裸接口要求调用方自己拿 CR3，三步里任何一步判空漏掉，就会把一个
 *   0 当作 CR3 传下去，结果读到一片无关内存却不报错。这四个 inline
 *   函数把三步串起来并逐步判空，出错统一返回 false。
 *
 * 【为什么是 static inline 而不是普通函数】
 *   它们只是转发，没有任何状态需要维护。做成 inline 之后零调用开销，
 *   也不会给 `XyWdk.lib` 增加任何符号。
 * @{
 */

/**
 * @brief 按 PID 读取目标进程内存
 *
 * @param[in]  ProcessId 目标进程 PID。
 * @param[in]  GuestVa   目标进程地址空间里的虚拟地址。
 * @param[out] Buffer    宿主侧接收缓冲区。
 * @param[in]  Size      读取字节数。
 *
 * @return bool 成功返回 true；PID 不存在、CR3 取不到、或目标页不可读返回 false。
 *
 * @warning 每次调用都会重新走一遍进程链表找 EPROCESS。放进循环里
 *          反复读不同地址时，请自己先取一次 CR3 再直接调
 *          @ref XyVmiReadMemory —— 否则链表遍历开销会占掉 90% 的时间。
 */
static inline bool XyVmiReadProcessMemory(UINT32 ProcessId, UINT64 GuestVa, void* Buffer, UINT64 Size) {
    UINT64 eprocess = XyVmiGetEprocessBase(ProcessId);
    if (!eprocess) return false;
    UINT64 cr3 = XyVmiGetProcessCr3(eprocess);
    if (!cr3) return false;
    return XyVmiReadMemory(cr3, GuestVa, Buffer, Size);
}

/**
 * @brief 按 PID 覆写目标进程内存
 *
 * @param[in] ProcessId 目标进程 PID。
 * @param[in] GuestVa   目标虚拟地址。
 * @param[in] Buffer    宿主机侧源数据。
 * @param[in] Size      写入字节数。
 *
 * @return bool 成功返回 true。
 *
 * @warning 高危操作，同 @ref XyVmiWriteMemory 。写之前建议先读回原值备份。
 */
static inline bool XyVmiWriteProcessMemory(UINT32 ProcessId, UINT64 GuestVa, const void* Buffer, UINT64 Size) {
    UINT64 eprocess = XyVmiGetEprocessBase(ProcessId);
    if (!eprocess) return false;
    UINT64 cr3 = XyVmiGetProcessCr3(eprocess);
    if (!cr3) return false;
    return XyVmiWriteMemory(cr3, GuestVa, Buffer, Size);
}

/**
 * @brief 按进程名读取目标进程内存
 *
 * @param[in]  ProcessName 进程镜像名（区分大小写，最多 15 字符）。
 * @param[in]  GuestVa     目标虚拟地址。
 * @param[out] Buffer      宿主侧接收缓冲区。
 * @param[in]  Size        读取字节数。
 *
 * @return bool 成功返回 true。
 *
 * @note 适用于调试场景里"我知道进程叫什么但懒得查 PID"。
 *       生产代码里请自己维护 PID，避免每次遍历进程链表。
 */
static inline bool XyVmiReadMemoryByName(const char* ProcessName, UINT64 GuestVa, void* Buffer, UINT64 Size) {
    UINT64 eprocess = XyVmiGetEprocessByName(ProcessName);
    if (!eprocess) return false;
    UINT64 cr3 = XyVmiGetProcessCr3(eprocess);
    if (!cr3) return false;
    return XyVmiReadMemory(cr3, GuestVa, Buffer, Size);
}

/**
 * @brief 按进程名覆写目标进程内存
 *
 * @param[in] ProcessName 进程镜像名。
 * @param[in] GuestVa     目标虚拟地址。
 * @param[in] Buffer      宿主机侧源数据。
 * @param[in] Size        写入字节数。
 *
 * @return bool 成功返回 true。
 *
 * @warning 高危操作，同 @ref XyVmiWriteMemory 。
 */
static inline bool XyVmiWriteMemoryByName(const char* ProcessName, UINT64 GuestVa, const void* Buffer, UINT64 Size) {
    UINT64 eprocess = XyVmiGetEprocessByName(ProcessName);
    if (!eprocess) return false;
    UINT64 cr3 = XyVmiGetProcessCr3(eprocess);
    if (!cr3) return false;
    return XyVmiWriteMemory(cr3, GuestVa, Buffer, Size);
}

/** @} */

/**
 * @defgroup FileHighLevel 受控文件句柄 C++ 便捷封装
 * @brief 把常见的"创建新文件"、"共享只读打开"、"排他独占打开"、"日志追加打开"浓缩为语义一目了然的单参调用
 * @details
 * 【为什么提供这组内联包装】
 *   @ref XyOpenFile 拥有完整灵活的 4 参数签名（路径 + 权限掩码 + 共享模式 + 创建处置），
 *   但在 90% 的日常驱动开发中，开发者只需要以下四种标准模式之一。
 *   这四个 `static inline` 辅助函数预先组合了最安全的权限与共享标志，避免填错位掩码。
 * @{
 */

/**
 * @brief 创建或覆盖任意后缀名文件，并返回读写句柄（默认排他独占）
 *
 * @details
 * 内部等价于 `XyOpenFile(Path, DesiredAccess, ShareMode, XYOS_FILE_CREATE_ALWAYS)`。
 * 若目标文件已存在，其原有内容会被立即清空为 0 字节；若不存在则创建新文件。
 *
 * @param[in] Path          目标文件绝对路径（如 `"\\EFI\\BOOT\\Xy_Os\\dump.bin"`）。
 * @param[in] DesiredAccess 访问权限掩码，默认为 `XYOS_FILE_ACCESS_READWRITE`。
 * @param[in] ShareMode     共享锁模式，默认为 `XYOS_FILE_SHARE_NONE`（排他独占）。
 *
 * @return XYOS_FILE_HANDLE 成功返回非 0 文件句柄；失败返回 `XYOS_INVALID_FILE_HANDLE (0)`。
 *
 * @see XyOpenFile, XyCloseFile
 */
static inline XYOS_FILE_HANDLE XyCreateFile(
    const char* Path,
    UINT32      DesiredAccess = XYOS_FILE_ACCESS_READWRITE,
    UINT32      ShareMode = XYOS_FILE_SHARE_NONE)
{
    return XyOpenFile(Path, DesiredAccess, ShareMode, XYOS_FILE_CREATE_ALWAYS);
}

/**
 * @brief 以共享只读模式（`READ` + `SHARE_READ`）打开现有文件
 *
 * @details
 * 内部等价于 `XyOpenFile(Path, XYOS_FILE_ACCESS_READ, XYOS_FILE_SHARE_READ, XYOS_FILE_OPEN_EXISTING)`。
 * 多个驱动或线程可以同时调用本函数打开同一个文件（例如读取无线网卡固件 `.bin` 或只读数据表），互不阻塞；
 * 但在只读句柄未关闭期间，其他模块无法对该文件发起写入或删除。
 *
 * @param[in] Path 现有文件的绝对路径（如 `"\\EFI\\BOOT\\Xy_Os\\fw\\fmacfw_8800d80_u02.bin"`）。
 *
 * @return XYOS_FILE_HANDLE 成功返回非 0 只读句柄；文件不存在或正被其他模块独占写锁定时返回 `0`。
 *
 * @see XyOpenFile, XyReadFile, XyCloseFile
 */
static inline XYOS_FILE_HANDLE XyOpenFileReadOnly(const char* Path) {
    return XyOpenFile(Path, XYOS_FILE_ACCESS_READ, XYOS_FILE_SHARE_READ, XYOS_FILE_OPEN_EXISTING);
}

/**
 * @brief 以排他独占读写模式（`READWRITE` + `SHARE_NONE`）打开现有文件
 *
 * @details
 * 内部等价于 `XyOpenFile(Path, XYOS_FILE_ACCESS_READWRITE, XYOS_FILE_SHARE_NONE, XYOS_FILE_OPEN_EXISTING)`。
 * 一旦成功获取该句柄，在调用 @ref XyCloseFile 释放之前，任何其他模块对该文件的打开、读取、写入、
 * 重命名或删除请求都会被主内核直接拒绝。
 *
 * @param[in] Path 现有文件的绝对路径。
 *
 * @return XYOS_FILE_HANDLE 成功返回非 0 独占读写句柄；文件不存在或已被其他句柄打开时返回 `0`。
 *
 * @see XyOpenFile, XyCloseFile
 */
static inline XYOS_FILE_HANDLE XyOpenFileExclusive(const char* Path) {
    return XyOpenFile(Path, XYOS_FILE_ACCESS_READWRITE, XYOS_FILE_SHARE_NONE, XYOS_FILE_OPEN_EXISTING);
}

/**
 * @brief 以尾部原子追加模式（`APPEND` + `SHARE_READ` + `OPEN_ALWAYS`）打开或自动创建文件
 *
 * @details
 * 内部等价于 `XyOpenFile(Path, XYOS_FILE_ACCESS_APPEND | XYOS_FILE_ACCESS_WRITE | XYOS_FILE_ACCESS_READ, XYOS_FILE_SHARE_READ, XYOS_FILE_OPEN_ALWAYS)`。
 * 若文件不存在则自动创建；每次调用 @ref XyWriteFile 时内核都会自动将游标定位到文件最末尾追加数据，
 * 非常适合第三方驱动记录自有运行日志或审计流水。同时开启了 `XYOS_FILE_SHARE_READ`，允许其他模块在
 * 日志写入期间只读查看该文件。
 *
 * @param[in] Path 日志或追加型数据文件的绝对路径。
 *
 * @return XYOS_FILE_HANDLE 成功返回非 0 追加句柄；失败返回 `0`。
 *
 * @see XyOpenFile, XyWriteFile, XyCloseFile
 */
static inline XYOS_FILE_HANDLE XyOpenFileForAppend(const char* Path) {
    return XyOpenFile(
        Path,
        XYOS_FILE_ACCESS_APPEND | XYOS_FILE_ACCESS_WRITE | XYOS_FILE_ACCESS_READ,
        XYOS_FILE_SHARE_READ,
        XYOS_FILE_OPEN_ALWAYS);
}

/**
 * @brief 向多端点复合 USB 外设（如 iGrentech AIC8800D80 `USB\VID_A69C&PID_8D81&MI_02`）的专用命令/消息端点（`EP2 OUT` / `EP2 IN`）发起批量传输
 *
 * @details
 * 自动在 `TimeoutMs` 高位附加 `XYOS_USB_BULK_USE_MSG_EP` 标志：
 * - 若目标设备在 `MI_02` 接口上暴露了独立的命令端点（`BulkOutMsgEpAddr` / `BulkInMsgEpAddr`），底层 xHCI 驱动直接投递至该命令环；
 * - 若目标设备处于 BootROM 阶段（如 `0xA69C:0x8D80` 仅暴露单组 Bulk 端点），底层自动回退至主 Bulk 环。
 *
 * @param[in]     SlotId          目标非系统盘 USB 设备的 `SlotId`（不可为系统 U 盘槽位）。
 * @param[in]     DirectionIn     传输方向：`true` = 读取固件确认消息（Msg IN），`false` = 发送 RWNX 控制消息（Msg OUT）。
 * @param[in,out] DataBuffer      消息缓冲区指针（上限 64KB）。
 * @param[in]     TransferLength  消息字节长度。
 * @param[in]     TimeoutMs       等待超时时间（毫秒，默认 3000ms）。
 *
 * @return bool 消息传输成功返回 `true`；超时或被内核安全拦截返回 `false`。
 *
 * @see XyXhciBulkTransfer, XyXhciFindUsbDeviceByVidPid
 */
static inline bool XyXhciBulkMsgTransfer(UINT8 SlotId, bool DirectionIn, void* DataBuffer, UINT32 TransferLength, UINT32 TimeoutMs = 3000) {
    return XyXhciBulkTransfer(SlotId, DirectionIn, DataBuffer, TransferLength, (TimeoutMs & 0x7FFFFFFFU) | XYOS_USB_BULK_USE_MSG_EP);
}

/**
 * @brief 按 `VendorId` 与 `ProductId` 快速查找已枚举的非系统盘 USB 外设（如查找 `0xA69C:0x8D81` 或 `0xA69C:0x8D80` 无线网卡）
 *
 * @param[in]  VendorId   目标 USB 厂商 ID（如 AICSemi `0xA69C`）。
 * @param[in]  ProductId  目标 USB 产品 ID（如运行态 `0x8D81`、BootROM 态 `0x8D80`；传 `0xFFFF` 则匹配该厂商任意产品）。
 * @param[out] OutInfo    输出匹配设备的完整画像结构体指针，不可为 `nullptr`。
 *
 * @return bool 找到目标设备并填充 `OutInfo` 返回 `true`；未找到返回 `false`。
 *
 * @see XyXhciGetUsbDeviceCount, XyXhciGetUsbDeviceInfo
 */
static inline bool XyXhciFindUsbDeviceByVidPid(UINT16 VendorId, UINT16 ProductId, XYOS_USB_DEVICE_INFO* OutInfo) {
    if (!OutInfo) return false;
    UINT32 count = XyXhciGetUsbDeviceCount();
    for (UINT32 i = 0; i < count; ++i) {
        XYOS_USB_DEVICE_INFO info = { 0 };
        if (XyXhciGetUsbDeviceInfo(i, &info)) {
            if (info.VendorId == VendorId && (ProductId == 0xFFFFU || info.ProductId == ProductId)) {
                *OutInfo = info;
                return true;
            }
        }
    }
    return false;
}

static inline bool XyDnsResolve(const CHAR8* DomainName, UINT32* OutIpv4, UINT32 TimeoutMs = 1200) {
    if (OutIpv4) *OutIpv4 = 0;
    if (!DomainName || DomainName[0] == '\0' || !OutIpv4) return false;

    // 1. Check if DomainName is already a literal IPv4 string (a.b.c.d)
    {
        UINT32 parts[4] = { 0, 0, 0, 0 };
        UINT32 idx = 0;
        bool hasDigit = false, isLiteral = true;
        for (UINT32 i = 0; DomainName[i] != '\0'; ++i) {
            CHAR8 c = DomainName[i];
            if (c >= '0' && c <= '9') {
                parts[idx] = parts[idx] * 10U + static_cast<UINT32>(c - '0');
                if (parts[idx] > 255U) { isLiteral = false; break; }
                hasDigit = true;
            } else if (c == '.') {
                if (!hasDigit || idx >= 3U) { isLiteral = false; break; }
                idx++;
                hasDigit = false;
            } else {
                isLiteral = false;
                break;
            }
        }
        if (isLiteral && idx == 3U && hasDigit) {
            *OutIpv4 = XYOS_IPV4_MAKE(parts[0], parts[1], parts[2], parts[3]);
            return (*OutIpv4 != 0);
        }
    }

    XYOS_NET_STATUS_INFO st = { 0 };
    if (!XyNetGetStatus(&st) || !st.IsWifiAssociated || st.LocalIpv4 == 0) return false;

    UINT8 qBuf[256];
    for (UINT32 i = 0; i < sizeof(qBuf); ++i) qBuf[i] = 0;

    // RFC 1035 DNS Header (12 bytes)
    qBuf[0] = 0x58; qBuf[1] = 0x59; // Transaction ID = 0x5859
    qBuf[2] = 0x01; qBuf[3] = 0x00; // Standard query, Recursion Desired (RD=1)
    qBuf[4] = 0x00; qBuf[5] = 0x01; // QDCOUNT = 1

    UINT32 pos = 12U;
    const CHAR8* p = DomainName;
    while (*p != '\0' && pos < 220U) {
        const CHAR8* labelStart = p;
        UINT8 labelLen = 0;
        while (*p != '\0' && *p != '.' && labelLen < 63U) {
            p++;
            labelLen++;
        }
        if (labelLen == 0) break;
        qBuf[pos++] = labelLen;
        for (UINT8 k = 0; k < labelLen; ++k) {
            qBuf[pos++] = static_cast<UINT8>(labelStart[k]);
        }
        if (*p == '.') p++;
    }
    qBuf[pos++] = 0x00; // Root label
    qBuf[pos++] = 0x00; qBuf[pos++] = 0x01; // QTYPE  = A (1)
    qBuf[pos++] = 0x00; qBuf[pos++] = 0x01; // QCLASS = IN (1)

    XYOS_SOCKET_HANDLE sock = XySocketCreate(XYOS_AF_INET, XYOS_SOCK_DGRAM, XYOS_IPPROTO_UDP);
    if (sock == 0 || sock == XYOS_INVALID_SOCKET_HANDLE) return false;

    UINT32 dnsServers[4] = {
        (st.DnsIpv4 != 0) ? st.DnsIpv4 : XYOS_IPV4_MAKE(223, 5, 5, 5),
        (st.GatewayIpv4 != 0) ? st.GatewayIpv4 : XYOS_IPV4_MAKE(119, 29, 29, 29),
        XYOS_IPV4_MAKE(223, 5, 5, 5),
        XYOS_IPV4_MAKE(119, 29, 29, 29)
    };

    XYOS_SOCKADDR dnsAddr = { 0 };
    dnsAddr.Family   = XYOS_AF_INET;
    dnsAddr.Port     = 53U;
    dnsAddr.Ipv4Addr = dnsServers[0];
    XySocketSendTo(sock, qBuf, pos, 0, &dnsAddr, nullptr);

    UINT8 rBuf[512];
    UINT32 rxLen = 0;
    bool resolved = false;
    UINT32 loops = (TimeoutMs == 0) ? 100U : ((TimeoutMs + 1U) / 2U);
    if (loops > 800U) loops = 800U;

    for (UINT32 w = 0; w < loops; ++w) {
        if (w > 0U && (w % 120U) == 0U) {
            dnsAddr.Ipv4Addr = dnsServers[(w / 120U) % 4U];
            XySocketSendTo(sock, qBuf, pos, 0, &dnsAddr, nullptr);
        }
        XyNetPollRx(4);
        if (XySocketRecvFrom(sock, rBuf, sizeof(rBuf), XYOS_MSG_DONTWAIT, nullptr, 0, &rxLen) && rxLen >= 28U) {
            UINT16 anCount = (static_cast<UINT16>(rBuf[6]) << 8) | static_cast<UINT16>(rBuf[7]);
            UINT32 rPos = pos; // Skip header + question section
            for (UINT16 a = 0; a < anCount && rPos + 12U <= rxLen; ++a) {
                if ((rBuf[rPos] & 0xC0U) == 0xC0U) {
                    rPos += 2U;
                } else {
                    while (rPos < rxLen && rBuf[rPos] != 0) {
                        if ((rBuf[rPos] & 0xC0U) == 0xC0U) { rPos += 2U; break; }
                        rPos += 1U + rBuf[rPos];
                    }
                    if (rPos < rxLen && rBuf[rPos] == 0) rPos++;
                }
                if (rPos + 10U > rxLen) break;
                UINT16 rType = (static_cast<UINT16>(rBuf[rPos]) << 8) | static_cast<UINT16>(rBuf[rPos + 1]);
                UINT16 rdLen = (static_cast<UINT16>(rBuf[rPos + 8]) << 8) | static_cast<UINT16>(rBuf[rPos + 9]);
                rPos += 10U;
                if (rPos + rdLen > rxLen) break;
                if (rType == 1U && rdLen == 4U) {
                    *OutIpv4 = XYOS_IPV4_MAKE(rBuf[rPos], rBuf[rPos + 1], rBuf[rPos + 2], rBuf[rPos + 3]);
                    resolved = (*OutIpv4 != 0);
                    break;
                }
                rPos += rdLen;
            }
            if (resolved) break;
        }
        XySleep(2);
    }

    XySocketClose(sock);
    return resolved;
}

/** @} */

#endif // __cplusplus
