/**
 * @file xyos_seh.h
 * @brief XyOS 裸机 DDK —— 微内核结构化异常引擎（SEH）的 C++ 保护伞
 *
 * @details
 * ============================================================================
 * 【为什么裸机内核需要自己的 SEH】
 * ============================================================================
 * 驱动运行在 Ring-0。一个野指针解引用（`Irp->Status` 指向未映射页）会触发
 * `#PF`；一次非法指令会触发 `#GP`。在没有保护伞的情况下，CPU 会进入内核的
 * 缺省异常处理器 —— 而那个处理器唯一能做的事就是停机。也就是说：
 *
 *     驱动里一行 `(void)*(volatile int*)0;` 就能让整台机器死掉。
 *
 * 这在桌面系统上尚可接受（进程被杀），但在"驱动是内核的一部分"的裸机
 * 微内核里是灾难性的：一个第三方驱动的 bug 会带走整个 XyOS。
 * 因此内核提供了一个"带降落伞的执行"原语：
 *
 *   `XySysExecuteGuardedCode(Caller, Context, Thunk, &SafeRip, &SafeRsp)`
 *
 * 它的语义是："请执行 Thunk。如果 Thunk 内部触发任何严重 CPU 异常，
 * 不要停机，而是把 CPU 现场改成跳转到 `*SafeRip` / `*SafeRsp` 继续执行，
 * 并把异常现场交给已注册的处理函数。"
 *
 * 本头文件的工作，就是把那个裸的 C 接口包装成 C++ 里写起来像
 * `try { ... } catch (...) { ... }` 的形态，同时**不引入任何运行时库依赖**
 * （没有 C++ 异常表、没有 RTTI、没有 `__CxxFrameHandler3`）。
 *
 * 【实现原理：为什么是 `operator+` 和 lambda，而不是宏拼字符串】
 *   `kernel_try { ... } kernel_except(ctx) { ... }` 展开后是：
 * @code
 *   GuardInternal::TryDispatcher() + [&](){ ...body... } + [&](kernel_exception* ctx){ ...handler... };
 * @endcode
 *   即：`TryDispatcher::operator+` 吃掉 body 闭包并返回一个 `TryBuilder`，
 *   `TryBuilder::operator+` 再吃掉 handler 闭包并在**这一刻**真正调用
 *   `RunGuarded(body, handler)`。这样做的价值在于：
 *     - 两个闭包都是**编译期可内联**的 lambda，没有虚函数、没有函数指针间接
 *       调用开销（除了一次必需的 `__cdecl` 跳板，见下）；
 *     - 注释与断点可以正常落在 `{ }` 内部，调试试错成本远低于纯宏拼接；
 *     - 参数（`ctx`）由 lambda 形参声明，类型天然正确，不可能写错类型。
 *
 * @version 2.0.0
 * @copyright Copyright (c) XyOS Core Team. All rights reserved.
 */

#pragma once
#include "xyos_arch.h"

#ifdef __cplusplus

/**
 * @defgroup xyos_seh_primitives SEH 底层基石（驱动不应直接调用）
 * @brief 由 `XyWdk.lib` 垫片实现、内部转发给内核的三个原语
 *
 * @details
 * 这三个函数是本头文件全部魔法的物理基础。它们由 `xyddk.cpp` 里的包装层
 * 实现（自动代传驱动身份句柄），驱动开发者**不需要**也不应该直接调用。
 * @{
 */
extern "C" {
/**
 * @brief 进入异常保护临界区，并把本层异常上下文挂到内核的 SEH 链上
 * @param[in] ctx 指向本层 `kernel_exception` 的指针，内核会把它压入链表头
 * @return 进入瞬间的 `RFLAGS` 快照，必须在离开时原样交还
 * @note "临界区"在此处的含义是关闭可屏蔽中断（清 `IF`），而不是加锁。
 */
UINT64 XyEnterCriticalSection(void* ctx);

/**
 * @brief 离开异常保护临界区，把 SEH 链头恢复成上一层，并复原 `RFLAGS`
 * @param[in] old_rflags 由 `XyEnterCriticalSection` 返回的原始 `RFLAGS`
 * @warning 必须与 `XyEnterCriticalSection` 严格配对，且顺序为后进先出。
 *          漏调用会让内核的 SEH 链表里残留一个**已出栈的栈帧指针**，
 *          之后任何一次异常都会跳到野地址。
 */
void   XyLeaveCriticalSection(UINT64 old_rflags);

/**
 * @brief 在保护伞下执行一段代码；若其中触发严重 CPU 异常则降落到安全点
 * @param[in]  Context   传给 Thunk 的不透明上下文指针
 * @param[in]  Thunk     需要被保护的代码（`__cdecl` 跳板，见下方解释）
 * @param[out] pSafeRip  异常发生时接收"降落点指令指针"的槽位
 * @param[out] pSafeRsp  异常发生时接收"降落点栈指针"的槽位
 *
 * @note 【为什么 Thunk 必须显式声明为 `__cdecl` 函数指针】
 *       内核侧的异常分发代码是按 `__cdecl`（x64 上等价于默认约定）来
 *       调用它的，并用它自己的汇编桩来建立"异常 → 降落点"的映射。
 *       如果把一个 C++ lambda 直接当函数指针传下去，编译器生成的
 *       lambda 调用运算符签名不一定兼容，且捕获了变量的 lambda 甚至
 *       无法退化为函数指针。因此这里多了一层 `BodyThunk<>` 跳板：
 *       它把 `void* Context` 还原成具体闭包类型再调用，从而既保持
 *       `__cdecl` 兼容性，又支持捕获。
 */
void   XyExecuteGuardedCode(void* Context, void(__cdecl* Thunk)(void*), UINT64* pSafeRip, UINT64* pSafeRsp);
}
/** @} */

/**
 * @struct kernel_exception
 * @brief 异常现场状态收容胶囊（C++ 宏内部依赖机制）
 *
 * @details
 * 每一次 `kernel_try` 都会在**自己的栈帧上**分配一个本结构体，并把它挂到
 * 内核的 SEH 链上。因此嵌套 `kernel_try` 天然支持，且内层先捕获、外层后兜底。
 *
 * @warning 本结构体**必须**位于被保护代码所在的那个栈帧上（不能是全局或
 *          堆对象）：异常降落后内核会直接把栈指针切到 `try_catch_rsp`，
 *          若本结构体不在那个栈帧范围内，读到的就是已被覆写的垃圾。
 */
struct kernel_exception {
    kernel_exception* previous;     ///< 指向上一层嵌套 `kernel_try` 的现场，构成 LIFO 链
    UINT64 try_catch_rip;           ///< 异常发生后汇编级降落点的指令指针
    UINT64 try_catch_rsp;           ///< 异常发生后汇编级降落点的栈顶指针
    UINT64 exception_handler;       ///< C++ 挽救闭包的跳板函数地址（由 `ExceptionHandlerStub` 填入）
    UINT64 parameter;               ///< 传给跳板的不透明参数（通常是被捕获闭包的地址）
    XYOS_TRAP_FRAME frame;          ///< 异常瞬间被冻结的 CPU 全量寄存器快照
};

/**
 * @brief SEH 保护伞的内部实现细节（不属于公开 API）
 * @details 命名空间加 `GuardInternal` 前缀，是为了在头文件里"隐藏"实现
 *          又不至于污染全局命名空间。驱动代码不应直接引用其中的任何名字。
 */
namespace GuardInternal {

/** @brief 剥离引用限定符，得到闭包的真实类型（用于实例化跳板模板） */
template<class T> struct remove_reference          { using type = T; };
template<class T> struct remove_reference<T&>      { using type = T; };
template<class T> struct remove_reference<T&&>     { using type = T; };
template<class T> using  remove_reference_t = typename remove_reference<T>::type;

/**
 * @brief 异常处理闭包的 `__cdecl` 跳板
 * @param[in,out] e         本层异常现场
 * @param[in]     parameter 指向用户处理闭包的指针
 *
 * @details
 * 这个函数实现"捕获后从何处继续执行"的关键一步：
 *   异常发生时 CPU 的 `Rip` 停在故障指令上。若直接返回到那里，只会
 *   再次触发同一异常，形成死循环。因此这里把 `frame.Rip/Rsp` 改写成
 *   `try_catch_rip/try_catch_rsp`（由内核在执行 `XyExecuteGuardedCode`
 *   时填好的"安全降落点"），于是内核恢复现场时就直接跳到 `kernel_except`
 *   之后的第一条指令。
 *
 * @note 先调用用户处理闭包、再改写现场，顺序不能反：用户处理函数里
 *       往往要读取 `ctx->frame.Rip` / `ctx->frame.ErrorCode` 来定位故障
 *       地址并打印日志；若先改写，读到的是降落点而不是故障点。
 */
template<typename HandlerType>
static void __cdecl ExceptionHandlerStub(kernel_exception* e, UINT64 parameter) {
    auto* handler = reinterpret_cast<HandlerType*>(parameter);
    (*handler)(e);
    if (e->try_catch_rip != 0 && e->try_catch_rsp != 0) {
        e->frame.Rip = e->try_catch_rip;
        e->frame.Rsp = e->try_catch_rsp;
    }
}

/**
 * @brief 被保护代码闭包的 `__cdecl` 跳板
 * @param[in] context 指向用户 body 闭包的指针
 * @details 存在的唯一目的：把"捕获变量的 C++ lambda"桥接到内核要求的
 *          `void(__cdecl*)(void*)` 函数指针形态。没有任何额外开销
 *          （`context` 只是把闭包地址原样转回来）。
 */
template<typename BodyType>
static void __cdecl BodyThunk(void* context) {
    auto* body = reinterpret_cast<BodyType*>(context);
    (*body)();
}

/**
 * @brief 保护伞的实际执行逻辑：挂链 → 执行 → 摘链
 * @param[in,out] body    被保护的用户闭包
 * @param[in,out] handler 异常发生时的用户处理闭包
 *
 * @details
 * 执行顺序刻意固定为：
 *   1. 在**当前栈帧**上零初始化 `kernel_exception`；
 *   2. 把闭包的地址与跳板地址写进结构体；
 *   3. `XyEnterCriticalSection` —— 关中断并挂链（此后任何异常都能降落）；
 *   4. `XyExecuteGuardedCode` —— 跑 body，异常则走 `ExceptionHandlerStub`；
 *   5. `XyLeaveCriticalSection` —— 摘链并恢复 `RFLAGS`。
 *
 * 【为什么 `parameter` 存的是 `&handler` 而不是 `&body`】
 *   异常路径只有 handler 会被调用。body 通过 `XyExecuteGuardedCode` 的
 *   `Context` 参数单独传递（见第 61 行），两条路径互不干扰。
 *
 * @warning 第 4 步是"可能不返回"的调用：如果 body 崩溃，控制流会经由
 *          内核的异常分发器 + `ExceptionHandlerStub` 直接落到 handler 里，
 *          再从 handler 返回。此时 `XyExecuteGuardedCode` 里的 C++ 栈帧
 *          是被**强行弹出**的，因此：
 *          - body / handler 里**绝对不能**存在带析构函数的对象
 *            （`std::string`、`std::lock_guard` 等），它们的析构函数永不会执行；
 *          - 也不能依赖 RAII 去解锁 —— 必须用 `XyLeaveIrql` 之类的显式调用。
 */
template <typename BodyFunc, typename HandlerFunc>
inline void RunGuarded(BodyFunc&& body, HandlerFunc&& handler) {
    kernel_exception ctx = { 0 };
    using RawHandlerType = typename GuardInternal::remove_reference_t<HandlerFunc>;
    using RawBodyType    = typename GuardInternal::remove_reference_t<BodyFunc>;

    ctx.parameter         = reinterpret_cast<UINT64>(&handler);
    ctx.exception_handler = reinterpret_cast<UINT64>(ExceptionHandlerStub<RawHandlerType>);

    UINT64 old_flags = XyEnterCriticalSection(&ctx);
    XyExecuteGuardedCode(
        reinterpret_cast<void*>(&body),
        &BodyThunk<RawBodyType>,
        &ctx.try_catch_rip,
        &ctx.try_catch_rsp
    );
    XyLeaveCriticalSection(old_flags);
}

/**
 * @brief `kernel_try` 与 `kernel_except` 之间的中间态，由 `operator+` 驱动
 * @tparam BodyType 已被捕获的 body 闭包类型
 */
template <typename BodyType>
struct TryBuilder {
    BodyType body;  ///< 被保护的代码（值捕获的闭包副本）
    /** @brief 接住 handler 闭包，并立即触发真正的受保护执行 */
    template <typename HandlerType>
    inline void operator+(HandlerType&& handler) { RunGuarded(body, handler); }
};

/**
 * @brief `kernel_try` 宏的语法起点
 * @details 它是整个"用 `+` 串联两个代码块"这套语法的第一个操作数。
 *          之所以需要它：C++ 里 `{ ... }` 不能直接作为表达式出现，
 *          而 `[&](){ ... }` 可以。`TryDispatcher() + lambda` 是让
 *          `kernel_try { }` 这种写法成立的最小代价方案。
 */
struct TryDispatcher {
    template <typename BodyType>
    inline TryBuilder<BodyType> operator+(BodyType&& body) { return TryBuilder<BodyType>{ body }; }
};

} // namespace GuardInternal

/**
 * @def kernel_try
 * @brief 裸机 C++ 结构化异常守护锚点（对标 MSVC 的 `__try`）
 *
 * @details
 * 把可能触发致命硬件异常的代码放进这个块。一旦内部触发 `#PF` / `#GP` /
 * `#UD` 等 CPU 异常，内核会终止该段执行并在配对的 `kernel_except` 中
 * 安全软着陆，绝不波及系统整体运转。
 *
 * @code
 * kernel_try
 * {
 *     *(volatile int*)0 = 1;      // 必然触发 #PF
 * }
 * kernel_except(ctx)
 * {
 *     XyDbgPrint("崩溃于 RIP=0x%llX, 错误码=0x%llX\n", ctx->frame.Rip, ctx->frame.ErrorCode);
 * }
 * @endcode
 *
 * @warning 块内**严禁**使用任何带析构函数的 C++ RAII 对象
 *          （`std::lock_guard`、`std::string`、`bstd::vector` 等）。
 *          异常路径会强行弹出栈帧，析构函数永远不会被调用。
 * @warning 块内的代码运行在**关中断**状态。严禁调用 `XySleep()` 或进行
 *          任何可能长时间阻塞的操作，否则整个核心会假死。
 */
#define kernel_try GuardInternal::TryDispatcher() + [&]()

/**
 * @def kernel_except
 * @brief 异常兜底捕获与着陆点（对标 MSVC 的 `__except`）
 *
 * @param ctx 接收现场参数的形参名，类型为 `kernel_exception*`。
 *            块内可查阅 `ctx->frame.Rip` / `ctx->frame.ErrorCode` /
 *            `ctx->frame.Rsp` 等字段精准剖析崩溃原因。
 *
 * @note 与 `kernel_try` 必须成对出现，且必须紧跟其后（中间不能插入其它
 *       语句），因为二者是同一个表达式被 `+` 拆开的两半。
 */
#define kernel_except(ctx) + [&](kernel_exception* ctx)

#endif // __cplusplus