/**
 * @file Boot_Memory.cpp
 * @brief XyOS 全局 C++ 内存操作符实现（统一接入内核主总线代理与审计系统）
 * @details 本文件是 bstd 容器族与所有内核 C++ 代码的**唯一内存出入口**。
 *          Boot_Memory.hpp 里声明的每一个全局 `operator new` / `operator delete`
 *          都在这里落地，并且**全部**转发到内核总线提供的池分配 API：
 *
 *          @verbatim
 *         用户代码 new T
 *                 │
 *                 ▼
 *          operator new(size)                 <-- 本文件
 *                 │
 *                 ▼
 *          AllocateAndZero(size)              <-- 本文件（顺手清零）
 *                 │
 *                 ▼
 *          XyAllocatePool(size)               <-- xyos_inline.h 的 static inline
 *                 │
 *                 ▼
 *          g_SysBus->OutMemoryApi.Allocate(g_MyModuleHandle, size)   <-- 内核
 *          @endverbatim
 *
 *          **为什么必须这样绕一圈，而不能直接用某个堆实现？**
 *          1. **模块身份（g_MyModuleHandle）**：每一次分配/释放都会把当前模块的
 *             句柄一起上报给内核。内核据此建立"哪个模块占了多少内存"的账本，
 *             模块卸载时可以整笔回收，从根上消除内核池泄漏 —— 这在长时间
 *             不重启的裸机系统里是生死攸关的。
 *          2. **地址空间归属**：内核池的物理页由内核统一管理，用户态式的
 *             `malloc` 在内核里根本不存在；即便移植一个，它申请的页也需要
 *             内核同意，等于还是要绕回总线。
 *          3. **越权释放检测**：释放时同样带句柄，内核能当场发现"A 模块释放了
 *             B 模块申请的内存"，而不是等到某天内存被踩烂后莫名其妙崩溃。
 *          4. **可审计/可限流**：所有分配都经过同一个漏斗，内核可以统计峰值、
 *             按模块限流、在压力下触发内存回收 —— 这些能力只有走总线才有。
 *
 *          **为什么所有分配都要 memset 清零？**
 *          裸机内核里"读到未初始化的内存"是极高频的 bug 源，而且症状往往
 *          是随机的数值错误，极难定位。清零的成本相对一次内核池分配几乎可以
 *          忽略，换来的是"任何忘记初始化的字段都是 0"这一强不变量。
 *          这也是本文件把 `AllocateAndZero` 抽成公共辅助函数的原因 ——
 *          让所有 new 路径**不可能**忘记清零。
 * @note 本文件刻意不定义任何 `static` 之外的辅助逻辑，也不引入 C++ 标准库：
 *       它是整个运行时里唯一允许直接接触内核 SDK 的 .cpp，保持极薄一层。
 * @version 1.1.0
 */
#include "xyddk.h"   ///< 引入微内核总线 SDK，提供 XyAllocatePool / XyFreePool / g_SysBus
#include "CRT.h"
#include "bstd/Boot_Memory.hpp"


/**
 * @var nothrow
 * @brief 全局不抛出版 new 的标签实例
 * @details 对应标准库的 `std::nothrow`。C++ 标准要求 `std::nothrow` 是
 *          一个具有外部链接的具名对象（用户代码会取它的地址传给
 *          `operator new(size, nothrow_t&)`），因此它必须**在这里**定义一次。
 *          `const` 在 C++ 里默认是内部链接，所以头文件里的 `extern const nothrow_t nothrow;`
 *          声明 + 本文件里的 `const nothrow_t nothrow;` 定义是标准做法；
 *          头文件声明已带 extern，故此处能正确形成外部链接。
 */
const nothrow_t nothrow;

/**
 * @brief 内部辅助：从内核池分配内存并强制清零
 * @param size 期望的字节数
 * @return 成功返回零初始化后的指针；物理内存耗尽返回 nullptr
 * @details 这是所有 `operator new` 的公共落地路径。抽成一个函数而不是
 *          在每个 new 里重复写三行，是为了保证"所有分配路径都清零"这个
 *          不变量不会因为某天新增一个 new 重载而被破坏。
 *
 *          【核心修复】通过总线宏进行分配，自动携带当前模块的 `g_MyModuleHandle` 句柄，
 *          内核审计因此能精确记账到本模块头上。
 * @note 返回 nullptr 而不抛异常：是否把 nullptr 升级成失败信号，由上层
 *       容器决定（vector 返回 false，list 抛 0x2F 软件异常）。
 *       这种"底层只报告事实、策略在上层"的分层是刻意设计的。
 */
static void* AllocateAndZero(size_t size)
{
    // 经由总线代理分配：句柄由宏自动带入，无需调用者关心
    void* ptr = XyAllocatePool(size);
    if (ptr != nullptr)
    {
        // 强制零初始化，消灭"读到未初始化内存"这一类最难定位的内核 bug
        memset(ptr, 0, size);
    }
    return ptr;
}

// =========================================================================
// 全局 C++ 操作符实现（覆盖编译器默认行为）
//
// 说明：这些函数是**替换**（replacement）而非重载。一旦在链接集合中出现，
//       编译器生成的所有 new/delete 都会调用它们。因此它们绝不能
//       反过来调用任何会触发 new 的东西（例如 printf、静态局部对象），
//       否则就是无限递归。本文件里它们只调用 memset 与内核总线。
// =========================================================================

/**
 * @brief 全局 operator new：从内核池分配 size 字节并清零
 * @param size 请求的字节数（由编译器自动填入）
 * @return 成功返回清零后的指针；失败返回 nullptr
 */
void* operator new(size_t size) {
    return AllocateAndZero(size);
}

/**
 * @brief 全局 operator new[]：数组版分配
 * @param size 请求的字节数（编译器会算上数组开销）
 * @return 同 operator new
 * @note 本实现不需要记录元素个数：元素的构造与析构都是容器自己用
 *       placement new / 显式 `~T()` 完成的，`delete[]` 也走我们自己的版本，
 *       因此不依赖传统 CRT 的"数组 cookie"机制。
 */
void* operator new[](size_t size) {
    return AllocateAndZero(size);
}

/**
 * @brief 不抛出版 operator new（nothrow 标签）
 * @param size 请求的字节数
 * @return 同 operator new（失败返回 nullptr，绝不抛异常）
 * @details 本实现中带不带 nothrow 标签行为完全一致 —— 因为裸机下我们
 *          本来就不会抛 `std::bad_alloc`。保留这个重载只是为了兼容
 *          `new (bstd::nothrow) T` 这种写法能编译通过。
 */
void* operator new(size_t size, const nothrow_t&) {
    return AllocateAndZero(size);
}

/**
 * @brief 不抛出版 operator new[]（nothrow 标签，数组）
 * @param size 请求的字节数
 * @return 同 operator new[]
 */
void* operator new[](size_t size, const nothrow_t&) {
    return AllocateAndZero(size);
}

/**
 * @brief 全局 operator delete：把内存归还内核池
 * @param ptr 待释放的指针（允许为 nullptr）
 * @details 【核心修复】通过总线宏进行释放，带上身份证明，内核审计会精准记录销毁。
 *          必须判空：C++ 标准保证 `delete nullptr` 是合法的 no-op，
 *          而 `XyFreePool(nullptr)` 的行为依赖内核实现，不能假设它接受空指针。
 */
void operator delete(void* ptr) {
    if (ptr) {
        // 经由总线代理释放：内核据此校验"是不是本模块申请的"，并更新账本
        XyFreePool(ptr);
    }
}

/**
 * @brief 全局 operator delete[]：数组版释放
 * @param ptr 待释放的指针
 * @details 直接复用标量版：两者的底层行为（归还内核池块）完全相同，
 *          因为本实现不使用数组 cookie。
 */
void operator delete[](void* ptr) {
    operator delete(ptr);
}

/**
 * @brief C++14 sized deallocation（标量）
 * @param ptr  待释放的指针
 * @param size 对象大小（由编译器提供）
 * @details 标准之所以引入 sized delete，是为了让分配器能按大小做分级回收。
 *          我们的内核池接口不支持按大小回收，因此这个 size 参数**用不上**，
 *          但重载必须存在，否则编译器在某些标准库算法上会走不到最优路径。
 *          用 `(void)size;` 明确表示"有意忽略"，避免 MSVC 的 C4100 警告。
 */
void operator delete(void* ptr, size_t size) {
    (void)size;
    operator delete(ptr);
}

/**
 * @brief C++14 sized deallocation（数组）
 * @param ptr  待释放的指针
 * @param size 数组字节数（由编译器提供，本实现忽略）
 */
void operator delete[](void* ptr, size_t size) {
    (void)size;
    operator delete(ptr);
}

// -------------------------------------------------------------------------
// C++17 硬件强对齐 new/delete（支持 alignas 关键字）
//
// 为什么需要单独一套？
//   `alignas(64) struct CacheLineAligned {...};` 这种类型要求首地址按 64
//   字节对齐（避免多核伪共享）。普通的 operator new 只保证 max_align_t
//   （x64 上是 16 字节）对齐，不满足要求。C++17 因此引入了带 align_val_t
//   参数的重载——但前提是**我们自己提供实现**，否则链接不上（裸机没有 CRT）。
// -------------------------------------------------------------------------

/**
 * @brief 强对齐 operator new
 * @param size 请求的字节数
 * @param al   对齐要求（由编译期 alignas 决定）
 * @return 成功返回按 al 对齐且清零的指针；失败返回 nullptr
 * @details 【核心修复】调用总线的强对齐分配宏 `XyAllocateAlignedPool`，
 *          自动将对齐要求上报给内核裁决 —— 内核知道哪些页需要保留对齐，
 *          才能在做内存整理/回收时不破坏这些约束。
 * @note 对齐分配与普通分配在释放路径上是**统一的**（都走 XyFreePool），
 *       因为内核池在块头里记录了分配方式，不需要调用者区分。
 */
void* operator new(size_t size, bstd::align_val_t al) {
    void* ptr = XyAllocateAlignedPool(size, (size_t)al);
    if (ptr != nullptr)
    {
        memset(ptr, 0, size);
    }
    return ptr;
}

/**
 * @brief 强对齐 operator new[]（数组）
 * @param size 请求的字节数
 * @param al   对齐要求
 * @return 同强对齐 operator new
 */
void* operator new[](size_t size, bstd::align_val_t al) {
    return operator new(size, al);
}

/**
 * @brief 强对齐 operator delete
 * @param ptr 待释放的指针（允许为 nullptr）
 * @param al  对齐要求（本实现忽略，内核池块头自带分配方式信息）
 * @details 释放统一走 `XyFreePool`：内核池在分配时记录了块大小与对齐方式，
 *          释放时不需要调用者再告诉它一遍。这正是"分配/释放必须走同一个
 *          分配器"原则的体现 —— 若这里改用 `free()` 之类，就是跨堆释放，
 *          会立刻破坏内核池。
 */
void operator delete(void* ptr, bstd::align_val_t al) {
    (void)al;
    if (ptr) {
        XyFreePool(ptr);
    }
}

/**
 * @brief 强对齐 operator delete[]（数组）
 * @param ptr 待释放的指针
 * @param al  对齐要求（忽略）
 */
void operator delete[](void* ptr, bstd::align_val_t al) {
    operator delete(ptr, al);
}

/**
 * @brief C++17 sized + 强对齐 delete（构造函数抛出时由编译器选用的清理路径）
 * @param ptr  待释放的指针
 * @param size 对象大小（忽略）
 * @param al   对齐要求（忽略）
 * @details 这个重载同时带 size 与 align，标准里用于"对齐分配在构造失败时
 *          的配对释放"。必须存在，否则 `new (align) T(...)` 在 T 的构造函数
 *          抛出时找不到配对释放函数。
 */
void operator delete(void* ptr, size_t size, bstd::align_val_t al) {
    (void)size;
    operator delete(ptr, al);
}
