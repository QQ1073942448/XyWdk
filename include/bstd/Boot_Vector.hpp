/**
 * @file Boot_Vector.hpp
 * @brief XyOS 内核级动态数组容器（STL vector 裸机克隆版，带自旋锁防并发）
 * @details 本文件实现的是**内核里最常用的容器**：一段连续的内存 + 三个游标。
 *          之所以内核也需要 vector，是因为大量场景（中断向量表、设备列表、
 *          待处理请求队列的快照）本质就是"长度在运行时才确定的数组"。
 *
 *          与用户态 std::vector 的关键差异（每一条都是踩过坑之后的决定）：
 *          1. **内存全部来自内核总线池**，经由全局 `operator new` 转发到
 *             `XyAllocatePool`，自动携带模块句柄，内核审计可精确记账与回收。
 *          2. **构造/扩容用 placement new，销毁用显式 `~T()` 调用**：
 *             裸机下没有 allocator_traits 那一套，容器必须自己精确控制
 *             "什么时候构造、什么时候析构"，绝不能出现"内存释放了但元素
 *             析构函数没跑"（例如持有内核对象引用的元素）这种泄漏。
 *          3. **元素搬运优先用移动而不是拷贝**：reserve 扩容时用
 *             `bstd::move` + 立即析构源元素，对持有堆指针的元素类型来说，
 *             这能避免一次额外的分配+释放，也避免了"深拷贝中途 OOM"。
 *          4. **内部带一把自旋锁**：内核里同一个设备对象常被多个核同时访问。
 *          5. **【关键漏洞修复】抛异常前必须主动解锁**：内核 SEH 走的是
 *             `kernel_try` / `kernel_except`（基于 TrapFrame 的跳转），
 *             **不是 C++ 的栈展开**，因此栈上的 spin_lock_guard 析构函数
 *             **不会被执行**。如果在持锁状态下抛 0x2F，锁就永久卡死，
 *             下一次任何核访问该容器都会死锁。所以所有越界路径都写成
 *             "先 m_lock.unlock()，再 AsmRaiseSoftwareException(...)"。
 *
 *          **OOM 策略**：与 std::vector 不同，本实现在分配失败时**返回 false**
 *          而不是抛 std::bad_alloc，让调用者决定如何降级（丢弃本批数据、
 *          换用更小的缓冲区、或自行上报）。只有"越界访问"这类编程逻辑错误
 *          才抛 0x2F 软件异常。
 * @version 1.1.0
 */

#pragma once

#include "xyddk.h"
#include "CRT.h"
#include "Boot_Memory.hpp"
#include "Boot_SpinLock.hpp"

/**
 * @brief 触发内核软件异常（由 Stl_Seh.asm 汇编实现的跳板）
 * @param ErrorCode     内核自定义错误码
 * @param ContainerName 出错容器的实名，崩溃转储里可直接看到
 * @note 必须是 `extern "C"`，否则与汇编符号对不上（汇编没有 C++ 名字修饰）。
 */
extern "C" void AsmRaiseSoftwareException(UINT64 ErrorCode, const char* ContainerName);


namespace bstd {

    /**
     * @class vector
     * @brief 连续内存动态数组（STL vector 的最小内核实现）
     * @tparam T 元素类型。为保证 reserve 时的"移动 + 析构"路径正确，
     *           T 应当是可移动构造且可析构的类型；本实现不要求 T 可拷贝
     *           （拷贝构造/拷贝赋值只在被实际调用时才会实例化）。
     * @details 内存模型：
     *          @verbatim
     *          m_Data ──┐
     *                   ▼
     *          +------+------+------+------+------+
     *          | [0]  | [1]  | [2]  | .... |      |   <- 已分配的原始内存
     *          +------+------+------+------+------+
     *          |<---------- m_Size --------->|
     *          |<-------------- m_Capacity ---------->|
     *          @endverbatim
     *          `[m_Size, m_Capacity)` 区间是"已分配但尚未构造对象"的原始内存，
     *          直接读写它是未定义行为；容器只在 push/emplace 时用 placement new
     *          把对象构造进去。
     * @note 所有会修改结构的方法都会加锁；但 `operator[]`、`begin()`、`end()`
     *       **不加锁**（它们只返回指针，加锁反而会让迭代器在使用期间失效），
     *       因此"拿迭代器遍历"这件事本身不是并发安全的，调用者需自行用
     *       spin_lock_guard 包住整段遍历。
     */
    template <typename T>
    class vector {
    public:
        typedef T* iterator;                ///< 迭代器就是裸指针（连续内存的红利）
        typedef const T* const_iterator;    ///< 只读迭代器

    private:
        T* m_Data;                          ///< 指向连续物理内存块的指针（可能为 nullptr）
        size_t m_Size;                      ///< 当前容器内已构造元素的数量
        size_t m_Capacity;                  ///< 已分配内存块能容纳的最大元素数量
        mutable bstd::spin_lock m_lock;     ///< 内部自旋锁；mutable 使 const 成员函数也能加锁

    public:
        // =========================================================================
        // 1. 构造与析构（Rule of 5）
        //    裸机内核里"五个特殊成员函数"必须全部显式定义，不能依赖编译器默认生成：
        //    默认生成的拷贝构造会做浅拷贝，两个 vector 会共享同一块内存，
        //    析构时对同一地址 delete 两次 —— 这是内核里最难查的一类崩溃。
        // =========================================================================

        /**
         * @brief 默认构造：空容器，不分配任何内存
         * @details 刻意不做任何预分配。内核里大量 vector 对象可能终生为空
         *          （例如某个未被启用的可选功能），预分配会白白占用内核池。
         */
        vector() : m_Data(nullptr), m_Size(0), m_Capacity(0) {}

        /**
         * @brief 析构：析构所有有效元素，并归还底层内存块
         * @details 执行顺序不可颠倒：必须先 `clear()` 让每个元素跑完析构函数，
         *          再 `::operator delete` 归还内存。若先还内存再析构，
         *          析构函数访问的就是已归还的内存（use-after-free）。
         * @note 用 `::operator delete` 而不是 `delete[]`：因为内存是用
         *       `::operator new(bytes)` 一次性申请的**原始内存**，元素的构造
         *       是我们自己用 placement new 逐个做的；`delete[]` 会额外去读
         *       数组 cookie 并逐个调用析构函数，那会与我们的手工管理重复析构。
         */
        ~vector() {
            clear();
            if (m_Data) {
                ::operator delete(m_Data);
            }
        }

        /**
         * @brief 深拷贝构造：按元素逐个拷贝构造到新的内存块
         * @param other 源容器
         * @details 先 `reserve(other.m_Size)` 一次性拿到恰好够用的内存
         *          （而不是反复 push_back 触发多次扩容），再逐个 placement new。
         *          若 reserve 失败（OOM），本对象保持为合法的空容器，
         *          而不是半残状态 —— 这是强异常安全保证。
         * @note other 的内部状态读取没有加锁：拷贝构造通常发生在对象
         *       尚未发布给其它核之前，加锁收益极低。
         */
        vector(const vector& other) : m_Data(nullptr), m_Size(0), m_Capacity(0) {
            if (other.m_Size > 0) {
                if (reserve(other.m_Size)) {
                    for (size_t i = 0; i < other.m_Size; ++i) {
                        new (&m_Data[i]) T(other.m_Data[i]);
                    }
                    m_Size = other.m_Size;
                }
            }
        }

        /**
         * @brief 拷贝赋值：清空自己后重新做深拷贝
         * @param other 源容器
         * @return *this
         * @details 自赋值检查必不可少：`v = v` 若不加检查，`clear()` 会把
         *          m_Size 清 0，然后再从已经被清空的源里拷贝 —— 数据全丢。
         */
        vector& operator=(const vector& other) {
            if (this != &other) {
                clear();
                if (reserve(other.m_Size)) {
                    for (size_t i = 0; i < other.m_Size; ++i) {
                        new (&m_Data[i]) T(other.m_Data[i]);
                    }
                    m_Size = other.m_Size;
                }
            }
            return *this;
        }

        /**
         * @brief 移动构造：直接接管源容器的物理指针（零开销转移）
         * @param other 源容器，转移后变为空容器
         * @details 只搬三个游标，一次内存分配、一次元素拷贝都不会发生。
         *          标记 `noexcept` 非常重要：标准库容器在扩容时会优先使用
         *          移动构造，但如果移动构造可能抛异常，为保持强异常安全，
         *          它会退回拷贝构造 —— 对内核而言那意味着成倍的分配开销。
         */
        vector(vector&& other) noexcept
            : m_Data(other.m_Data), m_Size(other.m_Size), m_Capacity(other.m_Capacity)
        {
            other.m_Data = nullptr;
            other.m_Size = 0;
            other.m_Capacity = 0;
        }

        /**
         * @brief 移动赋值：释放自身资源后接管源容器的物理指针
         * @param other 源容器，转移后变为空容器
         * @return *this
         * @details 同样需要自赋值检查，否则 `v = move(v)` 会先释放掉
         *          自己的内存，再从已置空的源里接管 nullptr。
         */
        vector& operator=(vector&& other) noexcept {
            if (this != &other) {
                clear();
                if (m_Data) {
                    ::operator delete(m_Data);
                }

                m_Data = other.m_Data;
                m_Size = other.m_Size;
                m_Capacity = other.m_Capacity;

                other.m_Data = nullptr;
                other.m_Size = 0;
                other.m_Capacity = 0;
            }
            return *this;
        }

        // =========================================================================
        // 2. 元素访问（迭代器与索引）
        // =========================================================================

        /// @brief 返回底层连续内存的首地址（可能为 nullptr）
        T* data() { return m_Data; }
        /// @brief 返回底层连续内存的首地址（只读）
        const T* data() const { return m_Data; }

        /**
         * @brief 返回当前元素数量（加锁读取）
         * @details 用 spin_lock_guard 包住读取，是为了防止读到"另一个核正在
         *          更新 m_Size 到一半"的中间值。锁守卫同时会关本核中断，
         *          因此本函数绝对不能放在中断服务例程里长时间调用。
         */
        size_t size() const {
            bstd::spin_lock_guard lock(m_lock);
            return m_Size;
        }

        /// @brief 返回当前已分配容量（加锁读取）
        size_t capacity() const {
            bstd::spin_lock_guard lock(m_lock);
            return m_Capacity;
        }

        /// @brief 判断容器是否为空（加锁读取）
        bool empty() const {
            bstd::spin_lock_guard lock(m_lock);
            return m_Size == 0;
        }

        /**
         * @brief 下标访问（不加锁、不做边界检查）
         * @param index 元素下标
         * @return 元素引用
         * @warning 不做边界检查是刻意的性能取舍：越界访问直接读到相邻内存，
         *          不会给出任何提示。需要安全检查请用 at()。
         */
        T& operator[](size_t index) { return m_Data[index]; }
        /// @brief 下标访问（只读版）
        const T& operator[](size_t index) const { return m_Data[index]; }

        /**
         * @brief 带边界检查的访问
         * @param index 元素下标
         * @return 元素引用
         * @details 越界时抛出 0xE0000001 软件异常（附带容器实名）。
         *          **抛出前必定解锁**，理由见文件头的第 5 条：内核 SEH 不做
         *          C++ 栈展开，栈上的 lock_guard 析构不会执行。
         * @note 最后的 `return reinterpret_cast<T*>(0)[0];` 永远执行不到，
         *       只是为了消除编译器"存在未返回值路径"的警告 ——
         *       汇编跳板在编译器眼里不是 noreturn 函数。
         */
        T& at(size_t index) {
            m_lock.lock();
            if (index >= m_Size) {
                m_lock.unlock(); // 【关键修复】：抛出异常前必须主动释放自旋锁！
                AsmRaiseSoftwareException(0xE0000001, "bstd::vector");
                return reinterpret_cast<T*>(0)[0]; // 抑制编译器警告的 Dummy 返回
            }
            T& ref = m_Data[index];
            m_lock.unlock();
            return ref;
        }

        /**
         * @brief 获取尾部元素（可写）
         * @return 最后一个元素的引用
         * @details 空容器时抛出 0xE0000002 软件异常；抛出前同样先解锁。
         */
        T& back() {
            m_lock.lock();
            if (m_Size == 0) {
                m_lock.unlock();
                AsmRaiseSoftwareException(0xE0000002, "bstd::vector");
                return reinterpret_cast<T*>(0)[0];
            }
            T& ref = m_Data[m_Size - 1];
            m_lock.unlock();
            return ref;
        }

        /**
         * @brief 获取尾部元素（只读）
         * @return 最后一个元素的常量引用
         */
        const T& back() const {
            m_lock.lock();
            if (m_Size == 0) {
                m_lock.unlock();
                AsmRaiseSoftwareException(0xE0000002, "bstd::vector");
                return reinterpret_cast<const T*>(0)[0];
            }
            const T& ref = m_Data[m_Size - 1];
            m_lock.unlock();
            return ref;
        }

        /**
         * @brief 获取头部元素（可写）
         * @return 第一个元素的引用
         * @details 空容器时抛出 0xE0000003 软件异常；抛出前先解锁。
         */
        T& front() {
            m_lock.lock();
            if (m_Size == 0) {
                m_lock.unlock();
                AsmRaiseSoftwareException(0xE0000003, "bstd::vector");
                return reinterpret_cast<T*>(0)[0];
            }
            T& ref = m_Data[0];
            m_lock.unlock();
            return ref;
        }

        /**
         * @brief 获取头部元素（只读）
         * @return 第一个元素的常量引用
         */
        const T& front() const {
            m_lock.lock();
            if (m_Size == 0) {
                m_lock.unlock();
                AsmRaiseSoftwareException(0xE0000003, "bstd::vector");
                return reinterpret_cast<const T*>(0)[0];
            }
            const T& ref = m_Data[0];
            m_lock.unlock();
            return ref;
        }

        /// @brief 指向首元素的迭代器
        iterator begin() { return m_Data; }
        /// @brief 尾后迭代器（m_Data + m_Size，解引用它非法）
        iterator end() { return m_Data + m_Size; }
        /// @brief 指向首元素的只读迭代器
        const_iterator begin() const { return m_Data; }
        /// @brief 尾后只读迭代器
        const_iterator end() const { return m_Data + m_Size; }

        // =========================================================================
        // 3. 核心动态容量扩伸逻辑
        // =========================================================================

        /**
         * @brief 预留线性连续物理空间（保证至少能容纳 new_capacity 个元素）
         * @param new_capacity 期望的最小容量
         * @return true  容量已满足要求（可能是原本就够，也可能是扩容成功）
         * @return false 物理内存耗尽（OOM），容器内容与容量全部保持原样
         * @details 流程与每一步的理由：
         *          ① 加锁读当前容量，若已经够用立刻返回，避免无谓分配；
         *          ② **在调用 `::operator new` 之前主动解锁**：
         *             全局 operator new 内部会去走内核总线（`XyAllocatePool`），
         *             那是一次可能触发内核内存管理器锁/调度的重操作。
         *             若我们握着容器锁去等内核池的锁，而内核池路径上又恰好
         *             回调到本容器（例如日志钩子），就是典型的**锁顺序死锁**。
         *             解锁后重新加锁，是拿一点点"期间被别人改了"的风险，
         *             换取"绝不死锁"的确定性 —— 内核里这笔交易永远划算。
         *          ③ 分配成功后重新加锁，把元素**移动**到新内存并立即析构源元素：
         *             移动而非拷贝，省掉一次深拷贝的分配；
         *             立即析构源元素，保证"每个对象恰好构造一次、析构一次"。
         *          ④ 先切换游标、**解锁**，最后才 `::operator delete(old_data)`：
         *             释放旧块也是重操作，绝不能在持锁状态下做；
         *             切换必须在解锁之前完成，否则别的核会看到"m_Data 已变但
         *             m_Capacity 还是旧值"的错乱状态。
         * @note 扩容采用"调用者决定新容量"的设计：push 系列按 8 → 16 → 32
         *       翻倍，而拷贝构造则精确申请恰好够用的量。翻倍策略使得 N 次
         *       push_back 的总分配次数是 O(log N) 而不是 O(N)。
         */
        bool reserve(size_t new_capacity) {
            m_lock.lock();
            if (new_capacity <= m_Capacity) {
                m_lock.unlock();
                return true;
            }

            // 【防重入死锁】：在调用全局 new 之前务必解锁，以便代理层正常工作
            m_lock.unlock();
            void* raw_mem = ::operator new(new_capacity * sizeof(T));
            m_lock.lock();

            if (!raw_mem) {
                m_lock.unlock();
                return false; // 【架构升级】：OOM 优雅降级，交还控制权
            }

            T* new_data = static_cast<T*>(raw_mem);

            if (m_Data) {
                // 老容器非空：逐个"移动构造到新家 + 析构旧对象"
                for (size_t i = 0; i < m_Size; ++i) {
                    new (&new_data[i]) T(bstd::move(m_Data[i]));
                    m_Data[i].~T();
                }
                T* old_data = m_Data;
                m_Data = new_data;
                m_Capacity = new_capacity;
                m_lock.unlock();

                // 旧内存块必须在解锁之后归还，避免持锁做重操作
                ::operator delete(old_data);
                return true;
            }

            // 首次分配：直接把游标指过去即可
            m_Data = new_data;
            m_Capacity = new_capacity;
            m_lock.unlock();
            return true;
        }

        // =========================================================================
        // 4. 元素插入与修剪
        // =========================================================================

        /**
         * @brief 尾部压入（左值拷贝）
         * @param element 被拷贝的元素
         * @return true 成功；false 表示扩容时 OOM，容器保持原样
         * @details 容量不足时先解锁再调 reserve（reserve 自己会加锁，
         *          持锁调用会**自己锁死自己** —— spin_lock 不可重入）。
         *          扩容成功后重新加锁，此时 m_Size 可能已被别的核改动，
         *          但因为我们刚刚保证了容量充足，直接就地构造是安全的。
         */
        bool push_back(const T& element) {
            m_lock.lock();
            if (m_Size >= m_Capacity) {
                // 初始容量取 8：太小会导致频繁扩容，太大则浪费内核页
                size_t new_cap = (m_Capacity == 0) ? 8 : m_Capacity * 2;
                m_lock.unlock();
                if (!reserve(new_cap)) return false;
                m_lock.lock();
            }
            new (&m_Data[m_Size]) T(element);
            m_Size++;
            m_lock.unlock();
            return true;
        }

        /**
         * @brief 尾部压入（右值移动，极大优化临时右值对象的提交开销）
         * @param element 被移动的元素，调用后处于有效但未指定状态
         * @return true 成功；false 表示扩容时 OOM
         */
        bool push_back(T&& element) {
            m_lock.lock();
            if (m_Size >= m_Capacity) {
                size_t new_cap = (m_Capacity == 0) ? 8 : m_Capacity * 2;
                m_lock.unlock();
                if (!reserve(new_cap)) return false;
                m_lock.lock();
            }
            new (&m_Data[m_Size]) T(bstd::move(element));
            m_Size++;
            m_lock.unlock();
            return true;
        }

        /**
         * @brief 尾部就地完美转发构造（动态容器的终极形态）
         * @tparam Args 元素构造函数参数类型
         * @param args 直接转发给 T 的构造函数的实参
         * @return true 成功；false 表示扩容时 OOM
         * @details 相比 push_back，emplace_back 连一个临时对象都不产生：
         *          参数被直接转发到 `new (&m_Data[m_Size]) T(...)` 的构造点。
         *          对于内核里那些构造成本高的对象（带自旋锁、带注册动作的），
         *          这是唯一不产生额外副作用的插入方式。
         */
        template <typename... Args>
        bool emplace_back(Args&&... args) {
            m_lock.lock();
            if (m_Size >= m_Capacity) {
                size_t new_cap = (m_Capacity == 0) ? 8 : m_Capacity * 2;
                m_lock.unlock();
                if (!reserve(new_cap)) return false;
                m_lock.lock();
            }
            new (&m_Data[m_Size]) T(bstd::forward<Args>(args)...);
            m_Size++;
            m_lock.unlock();
            return true;
        }

        /**
         * @brief 弹出末尾元素（只调用析构函数，不归还内存）
         * @details 容量保留是有意的：内核里"压入-弹出"往往成对频繁发生
         *          （例如一次请求处理的临时栈），若每次弹出都缩容，
         *          就会陷入"分配-释放"的抖动，把内核池碎片化。
         *          真正的内存回收发生在 clear() + 析构，或显式 shrink。
         */
        void pop_back() {
            bstd::spin_lock_guard lock(m_lock);
            if (m_Size > 0) {
                m_Size--;
                m_Data[m_Size].~T();
            }
        }

        /**
         * @brief 清空容器内所有有效元素，但不缩减线性表容量
         * @details 逐个显式调用析构函数（而不是用 delete[]），然后 m_Size 归零。
         *          内存块保留，供后续 push 复用。
         */
        void clear() {
            bstd::spin_lock_guard lock(m_lock);
            for (size_t i = 0; i < m_Size; ++i) {
                m_Data[i].~T();
            }
            m_Size = 0;
        }

        /**
         * @brief 擦除指定迭代器位置的元素
         * @param pos 指向要擦除元素的迭代器
         * @return 指向被擦除位置（即其后继元素移上来的位置）的迭代器；
         *         若 pos 非法则返回 end()
         * @details 连续内存无法"挖洞"，只能把后面的元素整体前移一位：
         *          1. 先析构 pos 处的对象；
         *          2. 对 `[pos, end()-1)` 区间，把后一个元素**移动构造**到
         *             当前位置，再析构后一个元素；
         *          3. m_Size 减一。
         *          这样每个元素仍恰好构造一次、析构一次。
         * @note 本操作是 O(n) 的，与 std::vector 一致。内核里若需要频繁
         *       中间删除，请改用 list 或 forward_list。
         * @note 与 at()/back()/front() 不同，这里用的是 RAII 锁守卫并且
         *       **不抛异常**（越界只是返回 end()），所以不存在"SEH 绕过
         *       析构导致死锁"的问题。
         */
        iterator erase(iterator pos) {
            bstd::spin_lock_guard lock(m_lock);
            if (pos < begin() || pos >= end()) return end();

            pos->~T();

            for (iterator it = pos; it < end() - 1; ++it) {
                new (it) T(bstd::move(*(it + 1)));
                (it + 1)->~T();
            }
            m_Size--;
            return pos;
        }
    };
}