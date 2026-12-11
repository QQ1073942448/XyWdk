/**
 * @file Boot_SpinLock.hpp
 * @brief XyOS 裸机自旋锁 (spin_lock) 与中断感知型 RAII 锁守卫 (spin_lock_guard)
 * @details 本文件是 bstd 容器族（vector / list / forward_list / unordered_map）能够
 *          在多核 SMP 环境下安全工作的地基。整个 XyOS C++ 运行时**不依赖任何操作系统
 *          的同步原语**，因此既不能使用 Win32 的 CRITICAL_SECTION，也不能使用
 *          pthread_mutex —— 唯一的办法就是利用 x86-64 硬件原子指令自己实现。
 *
 *          设计要点（为什么这么做）：
 *          1. **锁变量必须是 volatile**：编译器（尤其是 MSVC 在 /O2 下）会把"反复读取
 *             同一个普通变量"的循环优化成"只读一次、结果放进寄存器"。自旋等待如果被
 *             这样优化，就会变成死循环，永远看不到别人把锁释放。volatile 强制每次
 *             自旋都重新从内存读取，这是自旋锁正确性的第一条铁律。
 *          2. **获取锁用 _InterlockedExchange，不用"先读后写"**：读-改-写必须是硬件
 *             级不可分割的原子操作（xchg 指令自带 LOCK 锁总线语义）。如果用
 *             "if (m_lock == 0) m_lock = 1;" 这种代码，两个 CPU 可能同时读到 0，
 *             然后同时写 1，双双"成功"进入临界区 —— 这就是最经典的竞态。
 *          3. **自旋等待里先 _mm_pause() 再只读检查**：_mm_pause 是 Intel 推荐的
 *             自旋提示指令，能让超线程的兄弟逻辑核拿到执行机会、并降低流水线
 *             功耗与退出自旋时的分支预测惩罚；只读检查则避免每轮都发 LOCK 总线
 *             事务，把总线带宽留给真正干活的核。
 *          4. **守卫析构时按"进入前的 EFLAGS.IF"恢复中断，而不是无条件开中断**：
 *             这是内核代码最容易埋雷的地方，详见 spin_lock_guard 的说明。
 *
 * @note 本文件位于装载链的第 2 步（xyos_bstd.h），此时 xyos_arch.h 尚未被包含，
 *       因此这里不能引用任何 UINT32 / UINT64 之类的内核类型，只能使用编译器内建类型。
 * @version 1.1.0
 */

#pragma once
#if defined(_MSC_VER)
#include <intrin.h>   ///< 提供 _InterlockedExchange / _InterlockedCompareExchange / _mm_pause / _disable / _enable / __readeflags
#else
/* MinGW-w64 GCC / Clang 裸机内建兼容层（单条硬件指令等价，零运行时依赖） */
static inline long _InterlockedExchange(volatile long* Target, long Value) noexcept {
    return __atomic_exchange_n(Target, Value, __ATOMIC_SEQ_CST);
}
static inline long _InterlockedCompareExchange(volatile long* Destination, long Exchange, long Comparand) noexcept {
    long expected = Comparand;
    __atomic_compare_exchange_n(Destination, &expected, Exchange, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static inline void _mm_pause(void) noexcept {
    __asm__ __volatile__("pause" ::: "memory");
}
static inline unsigned long long __readeflags(void) noexcept {
    unsigned long long flags = 0;
    __asm__ __volatile__("pushfq; popq %0" : "=r"(flags) :: "memory");
    return flags;
}
static inline void _disable(void) noexcept {
    __asm__ __volatile__("cli" ::: "memory");
}
static inline void _enable(void) noexcept {
    __asm__ __volatile__("sti" ::: "memory");
}
#endif

/*
 * =============================================================================
 * 为什么必须写这一行 #pragma intrinsic —— 一个真实的链接期陷阱
 * =============================================================================
 * MSVC 默认（/Oi）会把下面这些函数**内联成单条指令**，不产生任何符号引用。
 * 但本库为了"不让编译器乱改内存清零循环"而显式打开了 /Oi-（见 CMakeLists.txt
 * 与 C++_Runtime.vcxproj 的 IntrinsicFunctions=false），于是它们退化成普通
 * 函数调用，而 MSVC 的 CRT 里**根本没有这些函数的实体**（它们是编译器内建，
 * 只在 /Oi 下存在）。结果就是：
 *
 *     error LNK2019: 无法解析的外部符号 _disable，
 *                    函数 test_lock_and_alloc 中引用了该符号
 *
 * 静态库阶段完全看不出来（.lib 不解析符号），只有真正链接内核/测试程序时才炸。
 *
 * #pragma intrinsic 的优先级高于 /Oi-：它只对列出的这几个名字强制生成内建指令，
 * **不影响**其它任何函数，因此既保住了 /Oi- 对 memset 等循环的约束，
 * 又让锁原语稳定拿到 cli/sti/mfence/lock cmpxchg 这种"一条指令"的形态。
 * ---------------------------------------------------------------------------
 */
#if defined(_MSC_VER)
#pragma intrinsic(_InterlockedExchange, _InterlockedCompareExchange)
#pragma intrinsic(_mm_pause, __readeflags, _disable, _enable)
#endif

namespace bstd {

    /**
     * @typedef lock_t
     * @brief 自旋锁内部的锁字类型（32 位有符号长整型）
     * @details 必须声明为 `volatile long`：
     *          - `long` 对应 x86 的 32 位自然字长，_Interlocked* 系列内建函数正是
     *            针对 32 位对齐整型提供的（64 位版本在 32 位目标上会退化为带
     *            总线锁的 cmpxchg8b，代价更高）；
     *          - `volatile` 禁止编译器把自旋过程中的重复读取提到循环外。
     *          锁字的取值约定：0 = 空闲，1 = 已被占用。
     */
    using lock_t = volatile long;

    /**
     * @class spin_lock
     * @brief 最小可用的非递归自旋互斥锁（SMP 安全，不关中断）
     * @details 语义等价于 std::mutex 的"忙等"版本：
     *          - 谁把 0 原子地写成 1，谁就拿到锁；
     *          - 谁把锁原子地写回 0，谁就释放锁。
     *
     *          **适用场景**：临界区极短（几条指令，例如容器里改一下 m_Size）、
     *          且临界区内**不会**睡眠、不会阻塞、不会再申请内存。
     *          **不适用场景**：临界区内要等 I/O、要调 XyAllocatePool 之类可能引起
     *          调度的操作。此时自旋会白白烧掉 CPU 时间片。
     *
     *          本锁**不关中断**，因此不能在中断服务例程（ISR）会访问同一把锁的
     *          场景下直接使用；那种场景必须配合 spin_lock_guard（它会先关中断）。
     *
     * @note 本锁不可重入：同一 CPU 连续两次 lock() 会永久自旋（自己等自己）。
     *       容器内部所有加锁点都经过核对，不存在嵌套加锁路径；如果外部使用者
     *       需要嵌套语义，请自行改用 spin_lock_guard 的层级约定。
     * @note 禁止拷贝：两把 spin_lock 若共享同一个锁字地址，会出现"复制出来的锁
     *       实际控制同一资源"的诡异现象，必须在编译期堵死。
     */
    class spin_lock {
    public:
        /**
         * @brief 构造函数：锁字初始化为 0（空闲状态）
         * @details 容器对象通常在全局区或内核池中构造，必须先处于"未占用"。
         *          C++11 的类内初始化不可用时，这是唯一可靠的起点。
         */
        spin_lock() : m_lock(0) {}

        /**
         * @brief 拷贝构造被删除（禁止复制锁对象）
         * @details 理由同 @ref spin_lock 说明：锁是"资源的身份"，不能被复制。
         */
        spin_lock(const spin_lock&) = delete;

        /**
         * @brief 拷贝赋值被删除（禁止复制锁对象）
         */
        spin_lock& operator=(const spin_lock&) = delete;

        /**
         * @brief 获取锁（阻塞式，拿不到就原地自旋）
         * @details 算法分两段：
         *          1. **快速路径**：直接 _InterlockedExchange(m_lock, 1)。若返回 0，
         *             说明锁原本空闲，一次原子事务就成功拿到，没有额外读内存开销。
         *          2. **慢速路径**：锁被别的核占着，进入自旋。每一轮先 _mm_pause()
         *             让出执行资源，再**用普通读取（只读）**探测 m_lock 是否为 0，
         *             只有看到 0 才再发一次原子事务。
         *             这种"写一次、只读多次"的策略就是 x86 上标准的
         *             test-and-test-and-set（TTAS）自旋锁，比每轮都发 LOCK 指令的
         *             test-and-set 快数倍，因为它大幅减少了缓存行在核间的弹跳。
         * @note 本函数没有任何超时/退让机制。在单核机器上，若持锁线程被抢占，
         *       等待者将一直自旋到时间片耗尽；因此本锁的临界区必须保证极短。
         */
        void lock() {
            // 快速路径：一次原子交换即可判定并取得锁
            if (_InterlockedExchange(&m_lock, 1) == 0) {
                return;
            }

            // 慢速路径：TTAS 自旋
            while (true) {
                // CPU 提示：本核正在忙等，降低功耗并让兄弟超线程拿到执行机会
                _mm_pause();

                // 只读探测：不产生总线锁事务，减少缓存行弹跳
                if (m_lock == 0) {
                    // 看到空闲后，再做一次原子交换把"看到"变成"抢到"
                    if (_InterlockedExchange(&m_lock, 1) == 0) {
                        return;
                    }
                }
            }
        }

        /**
         * @brief 尝试获取锁（非阻塞，拿不到立刻返回失败）
         * @return true  获取成功，调用者已进入临界区
         * @return false 锁已被其它 CPU 或其它执行流占用，调用者**没有**拿到锁
         * @details 使用 _InterlockedCompareExchange(m_lock, 1, 0)：
         *          - 若 m_lock 当前等于 0，则原子地写成 1，函数返回原值 0 → 成功；
         *          - 若 m_lock 当前不是 0，则不做任何修改，返回原值 → 失败。
         * @note 这是实现"崩溃原子门闩"（crash latch）的关键原语：内核在 BugCheck
         *       路径上需要保证**只有一个核**能进入崩溃转储流程，其它核必须立刻放弃，
         *       绝不能在崩溃现场再阻塞等待 —— 那种情况下锁永远不会被释放。
         */
        bool try_lock() {
            // 返回 0 表示 CAS 成功（原值为 0，且已被我们改成 1）
            return (_InterlockedCompareExchange(&m_lock, 1, 0) == 0);
        }

        /**
         * @brief 查询锁当前是否处于已占用状态（非阻塞，只读探测）
         * @return true  锁字非 0，锁已被某执行流占用
         * @return false 锁字为 0，锁当前空闲
         * @details 仅对 volatile 锁字做一次普通读取，不产生总线锁事务，
         *          也不修改锁状态。调用者可在忙等/轮询场景中配合
         *          _mm_pause() 使用，例如 FsMgr 的守护线程轮询退出条件。
         * @note 读到的结果是一个瞬时快照：返回 false 之后、调用者进入
         *       临界区之前，锁可能已被其他核抢走；需要"查询+抢占"原子
         *       语义时请改用 try_lock()。
         */
        bool is_locked() const {
            return m_lock != 0;
        }

        /**
         * @brief 释放锁（原子地把锁字写回 0）
         * @details 使用 _InterlockedExchange 而不是普通赋值 m_lock = 0，
         *          原因是普通写在 x86 上虽然对单条指令是原子的，但编译器可能把
         *          它重排到临界区代码之前，且不会产生完整的内存序屏障。
         *          xchg 指令隐含 LOCK 语义，天然带全屏障，保证临界区内的写操作
         *          在锁释放之前对其他核可见。
         * @warning 只能由**当前持锁者**调用。本实现不做持有者身份校验
         *          （裸机下省掉一次原子比较，且内核代码本就不该犯错）。
         */
        void unlock() {
            // xchg 自带全内存屏障，等价于 membar + 赋值
            _InterlockedExchange(&m_lock, 0);
        }

    private:
        lock_t m_lock;   ///< 锁字：0 = 空闲，1 = 已占用；必须 volatile 见文件头说明
    };

    /**
     * @class spin_lock_guard
     * @brief 中断感知型 RAII 锁守卫：关中断 + 自旋锁，析构时精确恢复原中断状态
     * @details 这是内核里真正拿来用的那把"锁"，spin_lock 只是它的底层零件。
     *
     *          **为什么还要额外关中断？**
     *          设想 CPU0 的普通代码路径拿到了锁 L，正在改容器；此时同一颗 CPU0
     *          上来一个中断，ISR 里也要去拿锁 L。因为 ISR 打断的是自己这个核，
     *          锁的持有者永远不可能运行到 unlock()，ISR 就会在该核上永久自旋 ——
     *          典型的单核自死锁。解决方法就是：**拿锁之前先关本核中断**，
     *          保证持锁期间没有任何 ISR 能在本核插入。
     *
     *          **为什么析构时不能无条件 _enable()？**
     *          锁会嵌套。外层守卫已经把 IF 清 0，内层守卫进入时看到的 IF 就是 0。
     *          如果内层析构时无条件开中断，就会在**外层的临界区内部**打开一个
     *          中断窗口，外层精心保护的代码瞬间失效。因此本守卫在构造时用
     *          __readeflags() 把进入前的 EFLAGS 快照下来（只有 IF 位有意义），
     *          析构时：
     *          - 进入前 IF = 1（中断本来开着）→ 出去时 _enable()，恢复开放；
     *          - 进入前 IF = 0（中断本来关着）→ 出去时 _disable()，**强制保持关闭**，
     *            即便临界区里有人偷偷开了中断，也要在这里收回来。
     *          这就是"进入什么状态，退出就是什么状态"的严格可嵌套语义。
     *
     *          **为什么先关中断再拿锁，而不是先拿锁再关中断？**
     *          顺序反过来会留下一个致命窗口：本核已经持锁但中断仍开着，此时
     *          ISR 插入并尝试拿同一把锁 → 自死锁。所以必须"先关中断，再拿锁"。
     *          对称地，释放时必须"先放锁，再恢复中断"。
     *
     * @note 本守卫是**不可拷贝、不可移动**的，因为它绑定了一个具体的临界区
     *       生命周期（栈上对象），复制它会导致 unlock 被调用两次。
     * @warning 在启用了中断的多核系统上，关中断只保证**本核**不被抢占，
     *          不能替代跨核互斥 —— 跨核互斥仍然依赖 spin_lock 的原子操作。
     *          两者是互补关系，缺一不可。
     */
    class spin_lock_guard {
    private:
        /*
         * ---------------------------------------------------------------------
         * 中断屏蔽原语的三个薄封装
         * ---------------------------------------------------------------------
         * 为什么不直接散着调 __readeflags() / _disable() / _enable()？
         * 因为它们**都是特权指令**：
         *   - cli / sti（_disable / _enable）在 Ring 3 执行会立刻触发
         *     0xC0000096 STATUS_PRIVILEGED_INSTRUCTION，进程当场被打死；
         *   - pushfq（__readeflags）在用户态虽然不报错，但读回来的 IF 位
         *     恒为 1，没有任何参考价值。
         *
         * 所以只要这套代码在 PC 用户态（DLL 形态、功能自测）里跑，
         * 就必须把"屏蔽中断"降级成空操作 —— 这不是妥协，而是语义上的正解：
         * 用户态进程本来就没有 ISR，也没有会被中断打断的临界区，
         * 唯一真实存在的并发是别的线程，而那部分由 spin_lock 的
         * lock cmpxchg / lock xchg 完整覆盖，一行逻辑都没被绕过。
         *
         * 开关由 XYCPP_HOST_BUILD 控制，它只在"宿主形态"构建里被定义
         * （DLL 与测试可执行文件，见 CMakeLists.txt）。**内核构建永远不定义它**，
         * 因此 XyOS 里跑的始终是真正的 cli/sti。
         * ---------------------------------------------------------------------
         */
#if defined(XYCPP_HOST_BUILD)
        /// @brief 宿主模式：伪造一个"中断开着"的 EFLAGS（IF=1），并真正关/开中断时改为空操作
        static long long CpuReadEflags() noexcept { return 0x202; }   ///< IF(0x200) | 保留位 1(0x2)
        static void      CpuDisableInterrupts() noexcept { }          ///< Ring 3 无 ISR，无需屏蔽
        static void      CpuEnableInterrupts() noexcept { }           ///< 同上
#else
        /// @brief 裸机模式：真实读取 EFLAGS（含 IF 中断标志位）
        static long long CpuReadEflags() noexcept { return (long long)__readeflags(); }
        /// @brief 裸机模式：真实执行 cli，关闭本核可屏蔽中断
        static void      CpuDisableInterrupts() noexcept { _disable(); }
        /// @brief 裸机模式：真实执行 sti，重新打开本核可屏蔽中断
        static void      CpuEnableInterrupts() noexcept { _enable(); }
#endif

        spin_lock& m_lock;      ///< 被管理的自旋锁（引用，生命周期由调用者保证）
        long long  m_old_flags; ///< 进入前的 EFLAGS 快照，仅使用 bit 9 (IF, 0x200)

    public:
        /**
         * @brief 构造：快照中断状态 → 关中断 → 获取自旋锁
         * @param lock 要保护的临界区所用的自旋锁
         * @details 三步顺序不可交换，理由见类说明。
         */
        explicit spin_lock_guard(spin_lock& lock) : m_lock(lock) {
            // ① 记录"进入前"的中断开关状态，bit 9 (0x200) 即 IF 位
            m_old_flags = CpuReadEflags();

            // ② 关闭本核中断，杜绝 ISR 在同一颗 CPU 上插入并自死锁
            CpuDisableInterrupts();

            // ③ 再做跨核互斥
            m_lock.lock();
        }

        /**
         * @brief 析构：释放自旋锁 → 按进入前的状态恢复中断
         * @details 顺序同样不可交换：必须先把资源让出去，再开中断；
         *          否则在"已开中断但锁还没放"的瞬间，ISR 有机会插进来拿同一把锁。
         */
        ~spin_lock_guard() {
            // ① 先释放跨核互斥
            m_lock.unlock();

            // ② 再恢复进入前的中断状态（严格对称，可嵌套）
            if (m_old_flags & 0x200) {
                // 进入时中断是开着的 → 恢复开放
                CpuEnableInterrupts();
            }
            else {
                // 进入时中断本来是关的 → 必须继续保持关闭，
                // 即便临界区内部有人误开了中断，也要在这里纠正回来
                CpuDisableInterrupts();
            }
        }

        spin_lock_guard(const spin_lock_guard&) = delete;
        spin_lock_guard& operator=(const spin_lock_guard&) = delete;

    };

} // namespace bstd
