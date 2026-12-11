/**
 * @file Boot_Thread.hpp
 * @brief XyOS 内核级线程控制容器（STL std::thread 裸机克隆版）
 * @details 本文件把 XyOS 内核的线程原语（`XyCreateThread` / `XyYield` /
 *          `XySleep` / `XySuspendThread` / `XyResumeThread` /
 *          `XyTerminateThread` / `XySetThreadPriority`）包装成标准 C++ 的
 *          `std::thread` 语义，使内核代码可以用现代 C++ 的 RAII 风格管理线程。
 *
 *          **为什么裸机内核需要 C++ 的 thread 语义？**
 *          因为内核里最容易出 bug 的地方就是"线程对象销毁了但线程还在跑"、
 *          "线程跑完了但没人回收它的上下文"、"启动失败却以为启动成功了"。
 *          这些问题在裸 C 里全靠人工纪律；而 std::thread 的
 *          joinable 状态机 + Rule of 5 能在编译期和运行期同时兜住它们。
 *
 *          **异常策略**：标准 C++ 在这些场景分别会抛 `std::system_error`
 *          或调用 `std::terminate()`；裸机没有这些机制，全部统一映射为
 *          0x2F 软件异常（见 Stl_Seh.asm），由内核 `kernel_try` /
 *          `kernel_except` 统一接管并转储现场。错误码段 `0xE0000100` ~
 *          `0xE0000106` 全部保留给本文件，详见各函数说明。
 *
 *          **装载顺序说明（重要）**：
 *          内核 SDK 的唯一入口 `xyddk.h` 按严格拓扑顺序装载：
 *          ① `xyos_def.h` ② `xyos_bstd.h`（会把本文件拉进来）
 *          ③ `xyos_arch.h` ④ `xyos_bus.h` ⑤ `xyos_seh.h` ⑥ `xyos_inline.h`。
 *          也就是说本文件被包含时，`xyos_inline.h` 里的那些 `static inline`
 *          线程 API **还没有定义**。因此这里必须**显式 `#include "xyos_inline.h"`**
 *          （它有 `#pragma once`，即使随后被第 ⑥ 步再包含一次也不会重复展开）。
 *          这行 include 不是可有可无的装饰，删掉它就必然编译失败。
 * @version 1.1.0
 */

#pragma once

#include "xyddk.h"

#if defined(XYOS_WDK_SDK) && !defined(XYOS_THREAD_PRIORITY_DEFINED)
#define XYOS_THREAD_PRIORITY_DEFINED 1
enum class XyThreadPriority : UINT32 {
    IDLE     = 0,
    NORMAL   = 1,
    HIGH     = 2,
    REALTIME = 3
};
#endif
#include "CRT.h"
#include "Boot_Memory.hpp"
#include "xyos_inline.h"   ///< 必须显式包含：见文件头"装载顺序说明"

/**
 * @brief 触发内核软件异常（由 Stl_Seh.asm 汇编实现的跳板）
 * @param ErrorCode     内核自定义错误码
 * @param ContainerName 出错容器/子系统实名，崩溃转储里可直接看到
 */
extern "C" void AsmRaiseSoftwareException(UINT64 ErrorCode, const char* ContainerName);

namespace bstd {

    /**
     * @class thread
     * @brief 线程句柄类（可移动、不可拷贝，析构时强制要求已 join 或 detach）
     * @details 与标准库一致的 Rule of 5：
     *          - 拷贝构造/拷贝赋值 = delete（一个内核线程不可能有两个句柄）；
     *          - 移动构造/移动赋值 = 转移句柄并让源对象变空；
     *          - 析构时若仍处于 joinable 状态 → 触发 0xE0000103（等同 std::terminate）。
     *
     *          **共享状态（SharedState）为什么必须放在堆上？**
     *          线程入口函数拿到的只是一个 `void*`，它必须在**线程启动之后**
     *          依然有效。若把状态放在 `thread` 对象里（栈上），一旦 thread
     *          对象先析构或 move，正在运行的线程就会读已释放内存。
     *          所以状态必须独立于 thread 对象，用引用计数的思路管理：
     *          谁最后放手（join 或 detach 后线程自己），谁来 delete。
     */
    class thread {
    public:
        /**
         * @class id
         * @brief 线程标识符（对应 std::thread::id）
         * @details 内部就是一个 UINT64 的 Tid，0 表示"无句柄"。
         *          用类而不是裸 UINT64，是为了防止"线程 id 与其它整数混用"
         *          这类低级错误在编译期被漏掉。
         */
        class id {
            UINT64 m_Tid;
        public:
            /// @brief 默认构造：无效 id（Tid = 0）
            id() noexcept : m_Tid(0) {}

            /// @brief 由内核 Tid 构造
            explicit id(UINT64 tid) noexcept : m_Tid(tid) {}

            /// @brief 相等比较
            bool operator==(id other) const noexcept { return m_Tid == other.m_Tid; }

            /// @brief 不等比较
            bool operator!=(id other) const noexcept { return m_Tid != other.m_Tid; }

            /// @brief 取出内核 Tid 原始值（供内核 API 使用）
            UINT64 get() const noexcept { return m_Tid; }
        };

    private:
        /**
         * @struct SharedState
         * @brief 线程共享状态机（纯裸机版，无虚函数表开销）
         * @details 为什么用"函数指针 + void*"而不是虚函数？
         *          虚函数需要一张 vtable，vtable 属于只读数据、需要在加载期
         *          重定位；而裸机内核模块的热加载对重定位处理更敏感。
         *          用一对 (executor, lambda_ptr) 就把"调用任意可调用对象"
         *          变成了纯数据驱动，不需要任何 vtable。
         *
         *          两个 volatile 布尔量是**跨核可见性**所必需的：
         *          - `is_finished`：工作线程置 true，join() 在别的核上轮询它。
         *            若不加 volatile，编译器会把 `while (!is_finished)` 优化成
         *            读一次寄存器后死循环，join 将永久挂起。
         *          - `is_detached`：主线程置 true 表示"不必等我回收"，
         *            工作线程退出时据此决定是否 delete 掉自己。
         */
        struct SharedState {
            volatile bool is_finished;   ///< 工作线程已执行完毕（跨核可见）
            volatile bool is_detached;   ///< 已 detach，线程退出时应自行释放状态
            void (*executor)(void*);     ///< 类型擦除后的调用入口
            void* lambda_ptr;            ///< 被调用对象（堆上的 lambda / 函数对象副本）

            /// @brief 初始化为"未完成、未分离、无执行体"
            SharedState() : is_finished(false), is_detached(false), executor(nullptr), lambda_ptr(nullptr) {}
        };

        id m_Id;              ///< 内核线程 Tid；0 表示不持有线程
        SharedState* m_State; ///< 堆上的共享状态；move 之后为 nullptr

        /**
         * @brief 类型擦除调用入口：调用被包装的可调用对象，并销毁它
         * @tparam F 可调用对象的具体类型
         * @param lambda_ptr 指向堆上 F 实例的指针
         * @details 这里必须在调用完立刻 `delete func`：函数对象是
         *          init_thread 时为本次调用专门 new 出来的，若不在
         *          线程结束时销毁，就是一个纯粹的、每次建线程必漏的泄漏。
         * @note 若用户的可调用对象在中途抛出 0x2F 软件异常，`(*func)()` 之后的
         *       代码不会执行；这是刻意的 —— 软件异常意味着内核即将转储现场，
         *       此时纠结几字节泄漏已经没有意义，反而可能因为访问已损坏的堆
         *       而掩盖真正的崩溃原因。
         */
        template <typename F>
        static void ExecutorThunk(void* lambda_ptr) {
            F* func = static_cast<F*>(lambda_ptr);
            (*func)();
            delete func;
        }

        /**
         * @brief 线程的真正入口（由内核在目标 CPU 上调用）
         * @param param 指向 SharedState 的指针
         * @details 顺序至关重要：
         *          ① 先执行用户函数；
         *          ② 再置 `is_finished = true`（此时 join() 的轮询才能观察到完成）；
         *          ③ 最后判断是否 detached —— 若是，则由**线程自己** delete 状态。
         *
         *          **为什么"释放状态"的责任有时在 join 侧、有时在线程侧？**
         *          因为两者是竞态关系，谁后离开谁负责：
         *          - 未 detach：join() 会一直等到 is_finished，然后由 join 侧 delete；
         *          - 已 detach：没人会等，所以线程退出前必须自己回收。
         *          而 detach() 里也检查了一次 `is_finished`，处理"线程已经跑完
         *          才 detach"的相反顺序。两个检查点合起来才覆盖全部时序。
         * @note 标记 `__cdecl` 是为了与内核 API `XyCreateThread` 声明的
         *       函数指针类型严格匹配；x64 上 __cdecl 与默认调用约定等价，
         *       但在 32 位目标下不加就会因调用约定不一致而破坏栈。
         */
        static void __cdecl ThreadEntryPoint(void* param) {
            SharedState* state = static_cast<SharedState*>(param);

            if (state->executor && state->lambda_ptr) {
                state->executor(state->lambda_ptr);
            }

            state->is_finished = true;

            if (state->is_detached) {
                delete state;
            }
        }

        /**
         * @brief 线程初始化公共流程（三个构造函数共用）
         * @tparam F 可调用对象类型
         * @param prio    内核线程优先级
         * @param apic_id 绑定的目标 CPU（0xFFFFFFFF 表示由内核调度器自由放置）
         * @param f       用户的可调用对象（lambda / 函数对象）
         * @details 步骤与失败处理：
         *          ① new SharedState —— 失败抛 0xE0000100（对应标准库
         *             `std::errc::resource_unavailable_try_again`）；
         *          ② 把可调用对象**拷贝/移动**到堆上 —— 必须拷贝，因为
         *             栈上的 lambda 在本函数返回后就消失了，而线程可能还没
         *             开始跑。失败抛 0xE0000101，并**先把刚分配的 state 释放**；
         *          ③ 调 `XyCreateThread` 让内核真正建线程 —— 返回 0 表示失败
         *             （资源受限），此时必须把 func_copy 与 state 都释放，
         *             再抛 0xE0000102。这三个清理动作一个都不能少，否则
         *             每次"建线程失败"都会泄漏一块内核池。
         *
         *          **类型推导要点**：`DecayedF = remove_reference<F>::type`，
         *          把 `int&` 之类的引用类型还原成值类型，因为我们要把对象
         *          **存起来**，不能存引用（引用指向的栈变量可能已经消失）。
         * @note apic_id 默认取 0xFFFFFFFF，是因为内核约定的"任意 CPU"哨兵值；
         *       若硬绑某个 APIC ID，该 CPU 繁忙时线程会一直排队。
         */
        template <typename F>
        void init_thread(XyThreadPriority prio, UINT32 apic_id, F&& f) {
            using DecayedF = typename bstd::remove_reference<F>::type;

            m_State = new SharedState();
            if (!m_State) {
                // 标准 C++ 会抛出 std::system_error(std::errc::resource_unavailable_try_again)
                AsmRaiseSoftwareException(0xE0000100, "bstd::thread");
                return;
            }

            DecayedF* func_copy = new DecayedF(bstd::forward<F>(f));
            if (!func_copy) {
                delete m_State;
                m_State = nullptr;
                AsmRaiseSoftwareException(0xE0000101, "bstd::thread");
                return;
            }

            m_State->lambda_ptr = func_copy;
            m_State->executor = &ExecutorThunk<DecayedF>;

            #if defined(XYOS_WDK_SDK)
            UINT64 tid = XyCreateThreadOnCore(ThreadEntryPoint, m_State, apic_id, static_cast<UINT32>(prio));
#else
            UINT64 tid = XyCreateThread(ThreadEntryPoint, m_State, apic_id, prio);
#endif
            if (tid == 0) {
                delete func_copy;
                delete m_State;
                m_State = nullptr;
                // 对应 std::system_error，底层线程资源受限
                AsmRaiseSoftwareException(0xE0000102, "bstd::thread");
                return;
            }

            m_Id = id(tid);
        }

    public:
        // =========================================================================
        // 构造、析构与生命周期管理（Rule of 5）
        // =========================================================================

        /// @brief 默认构造：不创建线程，处于非 joinable 状态
        thread() noexcept : m_Id(0), m_State(nullptr) {}

        /**
         * @brief 用可调用对象创建线程（默认优先级、不绑定 CPU）
         * @tparam Function 可调用对象类型
         * @param f 线程体
         * @note 标记 `explicit` 防止 `thread t = someLambda;` 这种隐式转换
         *       悄悄创建线程（创建线程是有副作用的操作，必须让代码显式可见）。
         */
        template <class Function>
        explicit thread(Function&& f) {
            init_thread(XyThreadPriority::NORMAL, 0xFFFFFFFF, bstd::forward<Function>(f));
        }

        /**
         * @brief 用可调用对象创建线程（指定优先级与目标 CPU）
         * @tparam Function 可调用对象类型
         * @param prio    内核线程优先级
         * @param apic_id 目标 CPU 的 APIC ID（0xFFFFFFFF = 任意）
         * @param f       线程体
         * @details 这是 XyOS 的**非标准扩展**：标准 std::thread 无法指定
         *          CPU 亲和性，而实时内核里"把中断处理线程绑到固定核"
         *          是降低抖动的常规手段。
         */
        template <class Function>
        thread(XyThreadPriority prio, UINT32 apic_id, Function&& f) {
            init_thread(prio, apic_id, bstd::forward<Function>(f));
        }

        /**
         * @brief 析构：若仍处于 joinable 状态，触发 0xE0000103 软件异常
         * @details 严格遵循 C++ 标准：销毁一个 joinable 的 thread
         *          **必须无条件终止程序**，因为此时既不能安全 join（可能死等），
         *          也不能安全 detach（线程可能正在访问本对象的资源）。
         *          标准库调 `std::terminate()`，我们调内核软件异常，
         *          效果等价但能带上容器实名与调用栈，便于定位。
         * @note 这条规则在实践中会抓出大量真实 bug：任何"忘记 join"的路径
         *       都会在对象离开作用域时立刻暴露，而不是等到内核随机崩溃。
         */
        ~thread() {
            if (joinable()) {
                // C++ 标准规定：销毁处于 joinable 状态的 thread 必须无条件触发 std::terminate()
                AsmRaiseSoftwareException(0xE0000103, "bstd::thread");
            }
        }

        thread(const thread&) = delete;
        thread& operator=(const thread&) = delete;

        /**
         * @brief 移动构造：转移线程句柄（零开销）
         * @param other 源对象，转移后变为非 joinable
         * @details 必须把 other 的 m_Id 与 m_State 都清空，否则 other 析构时
         *          会看到 joinable()==true 而触发 0xE0000103 ——
         *          这就使"移动"变成了"移动即崩溃"。
         */
        thread(thread&& other) noexcept : m_Id(other.m_Id), m_State(other.m_State) {
            other.m_Id = id(0);
            other.m_State = nullptr;
        }

        /**
         * @brief 移动赋值：先处理自己的旧句柄，再接管源句柄
         * @param other 源对象，转移后变为非 joinable
         * @return *this
         * @details 若自己原本是 joinable，标准要求等同 std::terminate()，
         *          因此先抛 0xE0000104；只有自己是空闲状态才能安全接管。
         */
        thread& operator=(thread&& other) noexcept {
            if (this != &other) {
                if (joinable()) {
                    // C++ 标准规定：覆盖一个 joinable 状态的 thread 等同于 std::terminate()
                    AsmRaiseSoftwareException(0xE0000104, "bstd::thread");
                }
                m_Id = other.m_Id;
                m_State = other.m_State;
                other.m_Id = id(0);
                other.m_State = nullptr;
            }
            return *this;
        }

        // =========================================================================
        // 核心同步与状态接口
        // =========================================================================

        /// @brief 是否持有可 join 的线程（Tid != 0）
        bool joinable() const noexcept {
            return m_Id.get() != 0;
        }

        /// @brief 返回线程标识符
        id get_id() const noexcept {
            return m_Id;
        }

        /**
         * @brief 等待线程结束并回收其共享状态
         * @details **为什么用 XyYield() 忙等，而不是内核的等待对象？**
         *          因为 XyOS 的线程 API 目前没有暴露"线程退出"这个可等待事件；
         *          而 XyYield 是"主动让出当前时间片"，不是"空转烧 CPU"，
         *          所以这个循环不会拖慢同核的其它线程。
         *          但它的确有一个代价：join 的响应延迟等于一个调度周期。
         *          若后续 SDK 提供了线程退出事件，这里应改为阻塞等待。
         *
         *          回收顺序：先 delete 状态，再把 m_State/m_Id 清空。
         *          必须清空 m_Id，否则本对象析构时会看到 joinable()==true
         *          而误触发 0xE0000103。
         * @note 若对非 joinable 对象调用 join，抛 0xE0000105
         *       （对应标准库 `std::errc::invalid_argument`）。
         * @warning **禁止 join 自己**：本实现没有检查 `get_id() == this_thread::get_id()`，
         *          因为那样会在单线程内核配置下引发误报；调用者必须自己避免。
         */
        void join() {
            if (!joinable()) {
                // 标准 C++ 会抛出 std::system_error(std::errc::invalid_argument)
                AsmRaiseSoftwareException(0xE0000105, "bstd::thread");
                return;
            }

            while (!m_State->is_finished) {
                XyYield();
            }

            delete m_State;
            m_State = nullptr;
            m_Id = id(0);
        }

        /**
         * @brief 分离线程：放弃回收责任，让线程退出时自己释放共享状态
         * @details 时序处理是这里最容易写错的地方：
         *          - 若**线程还在跑**：置 is_detached，线程在 ThreadEntryPoint
         *            末尾会自己 delete state；
         *          - 若**线程已经跑完**（is_finished 已为 true）：那么
         *            ThreadEntryPoint 早就执行过 `if (is_detached) delete state;`，
         *            当时 is_detached 还是 false，所以没人释放 —— 此时必须由
         *            本函数 delete。
         *          两个分支合起来保证 state 恰好被释放一次。
         * @note 对非 joinable 对象调用 detach，抛 0xE0000106。
         */
        void detach() {
            if (!joinable()) {
                AsmRaiseSoftwareException(0xE0000106, "bstd::thread");
                return;
            }

            m_State->is_detached = true;

            if (m_State->is_finished) {
                delete m_State;
            }

            m_State = nullptr;
            m_Id = id(0);
        }

        /**
         * @brief 交换两个线程句柄（不涉及内核调用，纯指针交换）
         * @param other 另一个线程对象
         * @details 提供 noexcept 的 swap，是为了让标准算法（排序、容器内部
         *          交换）能走"移动构造 + 移动赋值"的快速路径而不是拷贝路径。
         */
        void swap(thread& other) noexcept {
            id tmp_id = m_Id;
            SharedState* tmp_state = m_State;
            m_Id = other.m_Id;
            m_State = other.m_State;
            other.m_Id = tmp_id;
            other.m_State = tmp_state;
        }

        // =========================================================================
        // 基于现存 API 的 XyOS 专属扩展（标准 std::thread 没有这些）
        // =========================================================================

        /// @brief 挂起线程（非标准扩展）
        void suspend() { if (joinable()) XySuspendThread(m_Id.get()); }

        /// @brief 恢复被挂起的线程（非标准扩展）
        void resume() { if (joinable()) XyResumeThread(m_Id.get()); }

        /// @brief 在运行时调整线程优先级（非标准扩展）
        void set_priority(XyThreadPriority prio) {
#if defined(XYOS_WDK_SDK)
            (void)prio; /* WDK 安全白名单不开放第三方运行时篡改内核线程优先级 */
#else
            if (joinable()) XySetThreadPriority(m_Id.get(), prio);
#endif
        }

        /**
         * @brief 暴力强杀线程（非标准扩展）
         * @details 强制终止是**极度危险**的操作：目标线程可能正持有自旋锁、
         *          正在改内核数据结构、正处在内存分配的中途。强杀之后这些
         *          资源全部处于不一致状态，通常会导致后续的随机关联崩溃。
         *          仅在"内核即将关机 / 驱动即将强制卸载"这类不得不为的
         *          场景下使用，且调用后应立即假定共享数据已损坏。
         * @note 强杀后本对象主动清空句柄（避免析构时再触发 0xE0000103），
         *       因为内核已经不会再有"线程正常退出"这个事件了。
         */
        void terminate() {
            if (joinable()) {
#if defined(XYOS_WDK_SDK)
                /* WDK 安全白名单不开放强杀内核线程：降级为挂起并交由协作退出，避免持锁强杀引发死锁 */
                XySuspendThread(m_Id.get());
                if (m_State) {
                    m_State->is_detached = true;
                }
                m_State = nullptr;
                m_Id = id(0);
#else
                XyTerminateThread(m_Id.get());
                delete m_State;
                m_State = nullptr;
                m_Id = id(0);
#endif
            }
        }
    };

    // =========================================================================
    // std::this_thread 裸机克隆
    // =========================================================================

    /**
     * @namespace bstd::this_thread
     * @brief 当前线程相关的自由函数集合（对应 std::this_thread）
     * @details 这些函数不依赖具体的 thread 对象，直接向内核查询/操作"当前线程"。
     *          全部为 inline，因为它们只是对内核 SDK 的一层零成本转发。
     */
    namespace this_thread {
        /// @brief 返回当前线程的 id
        inline thread::id get_id() noexcept {
            return thread::id(XyGetCurrentTid());
        }

        /// @brief 主动让出当前时间片（协作式调度点）
        inline void yield() noexcept {
            XyYield();
        }

        /// @brief 睡眠指定毫秒数（会进入内核等待队列，不占 CPU）
        inline void sleep_for(UINT64 milliseconds) noexcept {
            XySleep(milliseconds);
        }
    }
}