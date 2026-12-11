/**
 * @file Boot_Map.hpp
 * @brief XyOS 内核级哈希表容器（STL unordered_map 裸机克隆版，开放寻址 + 墓碑删除）
 * @details 内核需要一个"按名字查对象"的容器：设备名 → 设备对象、符号名 → 地址、
 *          句柄 → 描述符。红黑树（std::map）每次比较都要走指针，缓存不友好；
 *          哈希表平均 O(1)，且节点全都挤在一段连续数组里，对内核更友好。
 *
 *          **为什么用开放寻址（open addressing）而不是链地址法（chaining）？**
 *          链地址法每个槽还要挂一个链表头，冲突时再去 new 节点 —— 在内核里
 *          意味着每次冲突都是一次内存分配，分配又可能失败、又要加锁。
 *          开放寻址把所有槽位一次性放在同一个数组里：查找、插入、删除全都是
 *          数组下标运算，零额外分配，天然对缓存友好，也不会产生堆碎片。
 *
 *          **为什么删除要用"墓碑"（tombstone）而不是直接清空槽位？**
 *          开放寻址的查找过程是"从哈希位置往后线性探测，遇到空槽就停"。
 *          如果删除时把槽直接置为空，那么位于该槽后面的同簇元素就永远
 *          查不到了（探测链被截断）。所以删除必须留下一个"已删除"标记：
 *          查找时**穿过**它继续找，插入时**优先复用它**。
 *          这也是本实现里每个槽位有两个状态位（occupied / deleted）的原因。
 *
 *          **关于"彻底剔除浮点运算"的一点如实说明**：
 *          哈希函数、索引计算、键比较全部是纯 64 位整数运算；唯一残留的浮点
 *          是一次编译期常量比较 —— 负载因子阈值 `0.7f`。它在编译期就被折叠成
 *          常量，运行时只做一次浮点乘/比较（内核在启动早期会初始化 FPU，
 *          这里不涉及 SSE 状态保存问题）。若目标是不允许任何浮点指令，
 *          把阈值改成 `(m_size + 1) * 10 / m_capacity >= 7` 即可等价替换。
 *
 *          **OOM 策略**：扩容失败时抛出 0xE0000004 软件异常，交由 SEH 引擎处理。
 *          因为哈希表一旦扩容失败，它就再无可用槽位，任何后续插入都会失败，
 *          静默返回错误码只会把问题推迟到不可预知的地方。
 * @version 1.1.0
 */

#pragma once

#include "xyddk.h"
#include "CRT.h"
#include "Boot_Memory.hpp"

#ifndef _SIZE_T_DEFINED
#define _SIZE_T_DEFINED
/**
 * @typedef size_t
 * @brief 无符号尺寸类型（防止与其他头文件重复定义）
 * @details 用 `_SIZE_T_DEFINED` 做守卫：本文件被独立包含时（例如在某个只
 *          需要哈希表的翻译单元里），Boot_Memory.hpp 可能已经定义过 size_t；
 *          而 C++ 允许相同类型的 typedef 重复声明，因此这里再加守卫更稳妥。
 */
typedef unsigned long long size_t;
#endif

/**
 * @brief 触发内核软件异常（由 Stl_Seh.asm 汇编实现的跳板）
 * @param ErrorCode     内核自定义错误码
 * @param ContainerName 出错容器的实名，崩溃转储里可直接看到
 */
extern "C" void AsmRaiseSoftwareException(UINT64 ErrorCode, const char* ContainerName);

namespace bstd {

    // =========================================================================
    // 哈希引擎（全部整数运算，无分支、无内存访问）
    // =========================================================================

    /**
     * @brief 整数键哈希函数（MurmurHash3 的 finalizer 变体）
     * @tparam T    可隐式转换为 size_t 的整数类型（或指针类型）
     * @param key   待哈希的键
     * @return 高位低位充分混合的 64 位哈希值
     * @details 为什么不能直接把 key 当哈希？
     *          因为哈希表的桶索引是 `hash % capacity`，而 capacity 是 8、16、32…
     *          这类 2 的幂。如果直接用 key，那么 key 的低若干位就直接决定桶号，
     *          于是"句柄 1、2、3、4…"这种高度规律的键会全部撞到相邻桶，
     *          探测链退化成线性表，复杂度从 O(1) 掉到 O(n)。
     *          下面这三步（异或右移 + 乘奇素数 + 异或右移）的作用就是**雪崩**：
     *          让键的任意一个 bit 变化都能扩散到全部 64 个 bit 上。
     *
     *          两个乘数 `0x85ebca6b` 与 `0xc2b2ae35` 是 MurmurHash3 里经过
     *          统计验证的混合常量（奇素数，保证在 2^64 模意义下可逆，
     *          即"不同的输入不会被映射成同一个输出"）。
     * @note 这不是密码学哈希，可被构造碰撞；内核里若担心恶意键，
     *       需要额外的随机种子（可结合 Boot_Random.hpp）。
     */
    template <typename T>
    inline size_t internal_hash(const T& key) {
        size_t k = (size_t)key;
        k ^= k >> 16;          // 高位信息下移，补偿后续乘法只看低位的特性
        k *= 0x85ebca6b;       // MurmurHash3 混合常量 1
        k ^= k >> 13;          // 再次扩散
        k *= 0xc2b2ae35;       // MurmurHash3 混合常量 2
        k ^= k >> 16;          // 最后一步折叠，保证低位也受高位影响
        return k;
    }

    /**
     * @brief C 字符串键哈希函数（FNV-1a 64 位变体）
     * @param key 以 '\0' 结尾的字符串指针（允许为 nullptr）
     * @return 字符串的 64 位哈希值；key 为 nullptr 时返回偏移基线的初值
     * @details **为什么字符串要用 FNV-1a 而不是上面的整数混合？**
     *          整型混合函数只看一个机器字；字符串是变长字节序列，必须逐字节
     *          累积，并且累积过程要对"字节顺序"敏感（"ab" 与 "ba" 必须不同）。
     *          FNV-1a 的做法是"先异或、再乘素数"：异或让本字节参与，
     *          乘法把已有状态扩散到高位，如此反复，任意一个字节的差别都会
     *          在最终结果里被放大。它比 djb2 等老式哈希的分布更均匀，
     *          且只有一条乘法指令，非常适合内核。
     *
     *          两个常量：`2166136261u` 是 FNV 偏移基线（32 位版初值，
     *          64 位完整版是 14695981039346656037ULL；这里保留 32 位初值
     *          以兼容既有行为），`16777619u` 是 FNV 素数。
     * @note 逐字节读取用 `(unsigned char)` 强制转换：`char` 在某些目标是
     *       有符号的，若汉字/扩展 ASCII 字节为负，直接参与异或会把符号位
     *       带进来，导致哈希结果不稳定。先转无符号是必须的。
     */
    inline size_t internal_hash(const char* key) {
        size_t hash = 2166136261u;
        if (key) {
            for (const char* p = key; *p != '\0'; ++p) {
                hash ^= (size_t)(unsigned char)(*p);
                hash *= 16777619u;
            }
        }
        return hash;
    }

    /**
     * @brief 通用键相等比较（依赖元素自身的 operator==）
     * @tparam T 键类型
     * @param a 左操作数
     * @param b 右操作数
     * @return 相等返回 true
     */
    template <typename T>
    inline bool internal_equal(const T& a, const T& b) {
        return a == b;
    }

    /**
     * @brief C 字符串键相等比较（内容比较，而非指针比较）
     * @param a 左字符串（可为 nullptr）
     * @param b 右字符串（可为 nullptr）
     * @return 内容相同返回 true
     * @details **为什么必须特化 char*？**
     *          泛型版本会做 `a == b`，对 `const char*` 那是**指针比较**，
     *          只有两个指针指向同一地址才算相等。而内核里键通常是运行时
     *          构造出来的临时字符串字面量副本，指针永远不相同 —— 于是
     *          "insert 进去的键永远查不到"，这是最经典的哈希表陷阱。
     *          因此这里必须改用 strcmp 做内容比较。
     *
     *          先判指针相等（同一地址必然内容相同，省一次 strcmp），
     *          再判空指针（避免把 nullptr 传给 strcmp 导致访问违例）。
     */
    inline bool internal_equal(const char* a, const char* b) {
        if (a == b) return true;
        if (!a || !b) return false;
        return strcmp(a, b) == 0;
    }

    // =========================================================================
    // 哈希表主体容器
    // =========================================================================

    /**
     * @class unordered_map
     * @brief 开放寻址哈希表（Key → Value，线性探测 + 墓碑删除）
     * @tparam Key   键类型（整数 / 指针 / const char*）
     * @tparam Value 值类型
     * @details 槽位状态机：
     *          | occupied | deleted | 含义                         |
     *          |----------|---------|------------------------------|
     *          | 0        | 0       | 空槽：查找遇到即停止         |
     *          | 1        | 0       | 有效元素                     |
     *          | 0        | 1       | 墓碑：查找穿过，插入可复用   |
     *          （occupied=1 且 deleted=1 是非法状态，代码里总是成对设置。）
     * @note 禁用拷贝：哈希表内部持有大块连续数组，隐式深拷贝在内核里
     *       意味着一次不可预期的大内存申请，必须由调用者显式决定。
     */
    template <typename Key, typename Value>
    class unordered_map {
    private:
        /**
         * @struct Pair
         * @brief 槽位条目：键值对 + 两个状态位
         * @details 把状态位**内嵌在槽位里**而不是单独开一个 bitmap，
         *          是为了让"状态 + 数据"落在同一个缓存行；否则每次探测都要
         *          访问两处内存，命中率减半。
         * @note 状态位放在 private 段、通过 getter/setter 访问，
         *       是为了防止外部代码把 occupied/deleted 改出非法组合。
         */
        struct Pair {
        public:
            Key first;         ///< 键
            Value second;      ///< 值
        private:
            bool occupied;     ///< true 表示本槽持有有效元素
            bool deleted;      ///< true 表示本槽是墓碑（曾有过元素，已被删除）
        public:
            /// @brief 默认构造：空槽（未占用、非墓碑）
            Pair() : occupied(false), deleted(false) {}

            /// @brief 本槽是否持有有效元素
            bool is_occupied() const { return occupied; }
            /// @brief 设置占用标志
            void set_occupied(bool value) { occupied = value; }
            /// @brief 本槽是否为墓碑
            bool is_deleted() const { return deleted; }
            /// @brief 设置墓碑标志
            void set_deleted(bool value) { deleted = value; }
        };

        Pair* table;                       ///< 槽位数组（用 ::operator new 申请的原始内存）
        size_t m_capacity;                 ///< 槽位总数（总是 2 的幂或调用者指定值）
        size_t m_size;                     ///< 有效元素个数（不含墓碑）

        /**
         * @brief 负载因子阈值：当 (m_size + 1) / m_capacity > 0.7 时触发扩容
         * @details 为什么要设这个上限？
         *          开放寻址的性能随负载因子急剧恶化：填充率 0.5 时平均探测
         *          长度约 1.5；0.7 时约 2~3；0.9 时飙升到 10 以上，且**失败查找**
         *          的代价比成功查找更高（要探测到空槽才停）。
         *          0.7 是"内存占用 vs 探测长度"的经典折中点。
         * @note 用 float 而非整数比例会让运行时多一条浮点比较指令；
         *       若目标平台禁止浮点，等价改写成
         *       `(m_size + 1) * 10 >= m_capacity * 7` 即可（注意溢出）。
         */
        static constexpr float load_factor_threshold = 0.7f;

        /**
         * @brief 计算键的桶索引前缀（尚未取模）
         * @param key 键
         * @return 哈希值
         * @details 单独抽出来的意义：让所有路径都用同一个哈希函数，
         *          避免"插入用一种、查找用另一种"这种致命不一致。
         */
        size_t hash_key(const Key& key) const {
            return internal_hash(key);
        }

        /**
         * @brief 查找已存在的键所在槽位（只读，不修改表）
         * @param key 要查找的键
         * @return 命中返回槽位指针；未命中返回 nullptr
         * @details 线性探测流程：
         *          ① 从 `hash % capacity` 开始；
         *          ② 逐槽往后看（到尾部后取模绕回头部，即环形探测）；
         *          ③ 遇到**空槽（既未占用也不是墓碑）就立即停止** —— 这表示
         *             这个键确实不存在，因为若存在，它的探测链一定经过这里；
         *          ④ 遇到墓碑则**跳过继续找**（墓碑不能截断探测链）；
         *          ⑤ 遇到占用且键相等的槽 → 命中。
         * @note 循环上限是 m_capacity 次：如果整张表都是墓碑（极端情况），
         *       必须有个终止条件，否则就是无限循环。
         */
        Pair* find_slot(const Key& key) const {
            if (!table || m_capacity == 0) return nullptr;
            size_t index = hash_key(key) % m_capacity;

            for (size_t i = 0; i < m_capacity; ++i) {
                size_t idx = (index + i) % m_capacity;
                if (!table[idx].is_occupied() && !table[idx].is_deleted()) return nullptr;

                if (table[idx].is_occupied() && internal_equal(table[idx].first, key))
                    return &table[idx];
            }
            return nullptr;
        }

        /**
         * @brief 查找可用的插入槽位（优先复用墓碑）
         * @param key 即将插入的键
         * @return 可用槽位指针；若整表都被有效元素占满则返回 nullptr
         * @details 与 find_slot 的区别在于"遇到墓碑怎么办"：
         *          - find_slot（查找）：墓碑要**穿过**，因为它后面可能还有元素；
         *          - find_empty_slot（插入）：墓碑可以**直接复用**，因为它已经
         *            不再持有有效数据，复用它不会截断任何已有探测链。
         *          实现上先记住第一个遇到的墓碑（tombstone），继续往后找；
         *          若能找到真正的空槽就优先用空槽（保留墓碑给以后的复用机会
         *          其实无所谓，但用空槽能让探测链更短），只有走到表尾都没
         *          空槽时才回头用那个墓碑。
         * @note 若整表全是有效元素（m_size == m_capacity），返回 nullptr，
         *       调用方（insert_internal）会把它翻译成错误码 2。
         */
        Pair* find_empty_slot(const Key& key) {
            size_t index = hash_key(key) % m_capacity;
            Pair* tombstone = nullptr;

            for (size_t i = 0; i < m_capacity; ++i) {
                size_t idx = (index + i) % m_capacity;
                if (!table[idx].is_occupied()) {
                    if (table[idx].is_deleted() && !tombstone)
                        tombstone = &table[idx];        // 记下第一个墓碑备用
                    else if (!table[idx].is_deleted())
                        return &table[idx];             // 真正的空槽，优先用
                }
            }
            return tombstone;   // 只有墓碑可用；或整表占满返回 nullptr
        }

        /**
         * @brief 内部插入（不做扩容检查，由调用方保证容量充足）
         * @param key   待插入的键（右值，会被移动进去）
         * @param value 待插入的值（右值，会被移动进去）
         * @return 0 成功；1 键已存在（不覆盖）；2 无可用槽位
         * @details 先查重再插入，是"不覆盖已有值"语义的实现基础：
         *          调用者能靠返回值 1 明确知道"这个键已经在了"。
         * @note 用移动语义而不是拷贝，避免键值类型（可能是带堆指针的对象）
         *       产生额外的深拷贝分配。
         */
        size_t insert_internal(Key&& key, Value&& value) {
            Pair* existing = find_slot(key);
            if (existing) return 1;

            Pair* slot = find_empty_slot(key);
            if (!slot) return 2;

            slot->first = bstd::move(key);
            slot->second = bstd::move(value);
            slot->set_occupied(true);
            slot->set_deleted(false);   // 复用的墓碑必须清掉"已删除"标记
            ++m_size;
            return 0;
        }

        /**
         * @brief 扩容/重建到指定容量，并把所有有效元素重新哈希搬迁
         * @param new_capacity 新的槽位总数
         * @details 步骤与理由：
         *          ① 先申请新数组 —— 若失败直接抛异常，**旧表完全没被动过**，
         *             这是强异常安全（不会出现"旧表已释放、新表没建好"的中间态）；
         *          ② 对新数组的每个槽位 placement new 出 Pair（状态位归零）；
         *          ③ 把 m_size 先清零，因为接下来逐个重插会重新累加；
         *          ④ 遍历旧表，把有效元素**移动**进新表（注意：桶索引会变，
         *             因为索引依赖 capacity，所以必须重新插入而不是简单拷贝）；
         *          ⑤ 逐个显式析构旧表槽位，再归还旧表内存。
         *
         *          **为什么不直接拷贝整块内存？** 因为桶索引是 `hash % capacity`，
         *          capacity 变了，同一个键的落点就变了。扩容必须重新哈希。
         * @note 重插时调用的 insert_internal 理论上不会失败（新表更空），
         *       若真返回 1（键重复）说明旧表本身就已有重复键，属于不该发生的
         *       内部不一致，此时静默跳过即可（元素仍在新表里有一份）。
         */
        void rehash_to(size_t new_capacity) {
            size_t old_capacity = m_capacity;
            Pair* old_table = table;

            void* raw_mem = ::operator new(sizeof(Pair) * new_capacity);
            if (!raw_mem) {
                // 【架构升级】：OOM 时不再粗暴蓝屏陪葬，抛出 0x2F 软件异常交由 kernel_try 拦截！
                AsmRaiseSoftwareException(0xE0000004, "bstd::unordered_map");
                return;
            }

            table = static_cast<Pair*>(raw_mem);
            m_capacity = new_capacity;

            for (size_t i = 0; i < m_capacity; ++i) {
                new (&table[i]) Pair();
            }

            m_size = 0;

            if (old_table) {
                // 只搬迁有效元素，墓碑直接丢掉（重建后不再需要）
                for (size_t i = 0; i < old_capacity; ++i) {
                    if (old_table[i].is_occupied()) {
                        insert_internal(bstd::move(old_table[i].first), bstd::move(old_table[i].second));
                    }
                }
                for (size_t i = 0; i < old_capacity; ++i) {
                    old_table[i].~Pair();
                }
                ::operator delete(old_table);
            }
        }

        /**
         * @brief 按默认策略扩容（首次 8 槽，之后翻倍）
         * @details 翻倍而不是"刚好够用"，是为了让连续 N 次插入的总重哈希次数
         *          保持 O(log N)（均摊 O(1)）。若每次只扩到刚好够，N 次插入
         *          会触发 N 次重哈希，总代价退化成 O(N^2)。
         */
        void rehash() {
            rehash_to((m_capacity == 0) ? 8 : m_capacity * 2);
        }

    public:

        /**
         * @class iterator
         * @brief 可写迭代器：按数组下标顺序遍历所有**有效**槽位
         * @details 哈希表的迭代顺序由哈希值与容量决定，**不保证**与插入顺序
         *          一致，也不保证扩容后保持不变。内核代码绝不能依赖遍历顺序。
         * @note 迭代器持有 (table, index, capacity) 三元组，所以扩容后
         *       所有旧迭代器立即失效 —— 与标准库一致。
         */
        class iterator {
            Pair* table;
            size_t index;
            size_t capacity;

            /**
             * @brief 跳过后面的非有效槽位（墓碑与空槽都要跳过）
             * @details end() 迭代器是用 `auto_advance=false` 构造的，
             *          避免在 m_capacity 处继续越界推进。
             */
            void advance() {
                while (index < capacity && !table[index].is_occupied())
                    ++index;
            }

        public:
            /**
             * @brief 构造迭代器
             * @param tbl   槽位数组
             * @param cap   槽位总数
             * @param idx   起始下标
             * @param auto_advance 是否立刻推进到第一个有效槽位
             *             （end() 必须传 false，否则会把 index 推过尾部）
             */
            iterator(Pair* tbl, size_t cap, size_t idx = 0, bool auto_advance = true)
                : table(tbl), index(idx), capacity(cap) {
                if (auto_advance) advance();
            }

            /// @brief 前进到下一个有效槽位
            iterator& operator++() { ++index; advance(); return *this; }

            /// @brief 不等比较（同时比较数组与下标，防止跨容器比较误判）
            bool operator!=(const iterator& other) const { return index != other.index || table != other.table; }

            /// @brief 相等比较
            bool operator==(const iterator& other) const { return index == other.index && table == other.table; }

            /// @brief 解引用，返回槽位（可直接访问 .first / .second）
            Pair& operator*() const { return table[index]; }

            /// @brief 成员访问
            Pair* operator->() const { return &table[index]; }
        };

        /**
         * @class const_iterator
         * @brief 只读迭代器（Const-Correctness 要求，用于 const 成员函数）
         * @details 与 iterator 逻辑完全一致，只是底层指针是 `const Pair*`，
         *          从而在编译期禁止通过它修改容器内容。
         */
        class const_iterator {
            const Pair* table;
            size_t index;
            size_t capacity;

            /// @brief 跳过非有效槽位
            void advance() {
                while (index < capacity && !table[index].is_occupied())
                    ++index;
            }

        public:
            /**
             * @brief 构造只读迭代器
             * @param tbl 槽位数组（只读）
             * @param cap 槽位总数
             * @param idx 起始下标
             * @param auto_advance 是否立刻推进到第一个有效槽位
             */
            const_iterator(const Pair* tbl, size_t cap, size_t idx = 0, bool auto_advance = true)
                : table(tbl), index(idx), capacity(cap) {
                if (auto_advance) advance();
            }

            /// @brief 前进到下一个有效槽位
            const_iterator& operator++() { ++index; advance(); return *this; }

            /// @brief 不等比较
            bool operator!=(const const_iterator& other) const { return index != other.index || table != other.table; }

            /// @brief 相等比较
            bool operator==(const const_iterator& other) const { return index == other.index && table == other.table; }

            /// @brief 解引用（只读）
            const Pair& operator*() const { return table[index]; }

            /// @brief 成员访问（只读）
            const Pair* operator->() const { return &table[index]; }
        };

        /// @brief 默认构造：空表，不分配任何槽位
        unordered_map() : table(nullptr), m_capacity(0), m_size(0) {}

        /// @brief 析构：析构所有槽位并归还数组内存
        ~unordered_map() { clear(); }

        // 禁用拷贝：一次隐式深拷贝在内核里意味着不可预期的大内存申请
        unordered_map(const unordered_map&) = delete;
        unordered_map& operator=(const unordered_map&) = delete;

        /**
         * @brief 预分配哈希表容量（避免运行时反复重哈希）
         * @param[in] n 预期的最小槽位数量
         * @details 内核里典型的用法是"已知大概要放多少对象，启动时一次 reserve 到位"，
         *          这样运行期就不会因为扩容而在任意时刻发起大内存申请
         *          —— 扩容时机不可控是内核延迟毛刺的常见来源。
         * @note 只能增不能减：传一个更小的值不会被理会（缩容请 clear）。
         */
        void reserve(size_t n) {
            if (n > m_capacity) {
                rehash_to(n);
            }
        }

        /**
         * @brief 清空哈希表并释放底层数组内存
         * @details 显式对每个槽位调用 `~Pair()`，再归还内存 —— 顺序不能反，
         *          否则析构函数会访问已归还的内存。
         *          注意本函数把 m_capacity 也归零，即**归还全部内存**，
         *          与 vector::clear() 保留容量的行为不同（对大数组来说，
         *          内核更看重尽快把页还回去）。
         */
        void clear() {
            if (table) {
                for (size_t i = 0; i < m_capacity; ++i) {
                    table[i].~Pair();
                }
                ::operator delete(table);
                table = nullptr;
            }
            m_size = 0;
            m_capacity = 0;
        }

        /// @brief 返回有效元素个数
        size_t size() const { return m_size; }

        /// @brief 判断表是否为空
        bool empty() const { return m_size == 0; }

        /**
         * @brief 插入键值对（移动语义）
         * @param key   键（右值）
         * @param value 值（右值）
         * @return 0 表示成功；1 表示键已存在；2 表示无空槽
         * @details 先判负载因子再插入：用 `(m_size + 1)` 而不是 `m_size`
         *          是因为本次插入会让元素数加一，必须按"插入后"的负载
         *          判断是否需要扩容，否则会先插入再立刻撞上限。
         * @note 返回码而非抛异常，是为了让调用者能区分"键重复"（业务正常情况）
         *       与"内存耗尽"（需要处理），二者语义完全不同。
         */
        size_t insert(Key&& key, Value&& value) {
            if (m_capacity == 0 || (m_size + 1.0f) / m_capacity > load_factor_threshold) {
                rehash();
            }
            return insert_internal(bstd::move(key), bstd::move(value));
        }

        /**
         * @brief 插入键值对（拷贝语义）
         * @param key   键（左值，会被拷贝）
         * @param value 值（左值，会被拷贝）
         * @return 0 表示成功；1 表示键已存在；2 表示无空槽
         * @details 与移动版的唯一区别是这里把拷贝逻辑内联展开，
         *          而不是转调 insert_internal（后者只接受右值）。
         */
        size_t insert(const Key& key, const Value& value) {
            if (m_capacity == 0 || (m_size + 1.0f) / m_capacity > load_factor_threshold) {
                rehash();
            }

            Pair* existing = find_slot(key);
            if (existing) return 1;

            Pair* slot = find_empty_slot(key);
            if (!slot) return 2;

            slot->first = key;
            slot->second = value;
            slot->set_occupied(true);
            slot->set_deleted(false);
            ++m_size;
            return 0;
        }

        /**
         * @brief 按键删除元素
         * @param key 要删除的键
         * @return 0 表示成功；1 表示未找到该键
         * @details **只置墓碑，不真正析构槽位里的键值对象**：
         *          因为开放寻址的槽位是数组里的一块固定内存，析构后再被
         *          复用需要重新构造，逻辑更复杂；而且键值类型可能是平凡类型
         *          （整数、指针），析构本来就是空操作。槽位里残留的数据
         *          在下次插入时会被直接赋值覆盖。
         * @note 墓碑不减少 m_capacity，因此"反复插入-删除"会让墓碑不断累积，
         *       最终导致探测链变长。内核里若存在这种使用模式，应定期
         *       用 reserve 或重建表来清理墓碑。
         */
        size_t erase(const Key& key) {
            Pair* entry = find_slot(key);
            if (!entry) return 1;

            entry->set_occupied(false);
            entry->set_deleted(true);
            --m_size;
            return 0;
        }

        /**
         * @brief O(1) 极速擦除（通过可变迭代器）
         * @param pos 指向要擦除槽位的迭代器
         * @details 因为迭代器本身就持有槽位指针，所以不需要再算一次哈希，
         *          这是哈希表删除的最快路径。
         * @note 传入 end() 时安全忽略。
         */
        void erase(iterator pos) {
            if (pos != end()) {
                pos->set_occupied(false);
                pos->set_deleted(true);
                --m_size;
            }
        }

        /**
         * @brief O(1) 极速擦除（通过常量迭代器，包含类型校验规避）
         * @param pos 指向要擦除槽位的只读迭代器
         * @details 只读迭代器无法直接给出可写的槽位指针，因此用 const_cast
         *          把 `const Pair*` 转回 `Pair*`。这个转换在这里是**安全的**，
         *          因为底层数组本身不是 const 的（const_iterator 只是在
         *          接口层面限制写入），不会触发"修改真正只读内存"的未定义行为。
         * @note 由于 const_iterator 与 iterator 是不同的类型，无法直接和
         *       end() 比较，因此这里临时构造一个容量即尾位置的哨兵来判定。
         */
        void erase(const_iterator pos) {
            const_iterator cend_it(table, m_capacity, m_capacity, false);
            if (pos != cend_it) {
                Pair* entry = const_cast<Pair*>(&*pos);
                entry->set_occupied(false);
                entry->set_deleted(true);
                --m_size;
            }
        }

        /**
         * @brief 重载数组下标操作符（不存在则创建）
         * @param key 键
         * @return 值对象的引用，可直接读写
         * @details 若键不存在则自动插入一个**默认构造**的值。这与标准库
         *          `operator[]` 语义一致，但内核里要小心：一次"读取不存在的键"
         *          会静默地产生一个新元素，从而让 size() 变大。
         * @note 若此过程中触发 OOM，将抛出 0xE0000005 软件异常。
         *       最后的 dummy return 与 vector::at 同理，只为消除警告。
         */
        Value& operator[](const Key& key) {
            Pair* entry = find_slot(key);
            if (!entry) {
                insert(key, Value());
                entry = find_slot(key);
                if (!entry) {
                    // 【安全兜底】：如果 insert 遭遇了 OOM 却没有被 Catch 或者外部忽略了，
                    // 这里绝对不能返回 nullptr 引用。再次抛出异常，并使用 Dummy 转换抑制编译器警告。
                    AsmRaiseSoftwareException(0xE0000005, "bstd::unordered_map");
                    return reinterpret_cast<Pair*>(0)->second;
                }
            }
            return entry->second;
        }

        // =================================================================
        // 可变与常量状态分离的访问接口
        // =================================================================

        /// @brief 可写迭代器：指向第一个有效槽位
        iterator begin() { return iterator(table, m_capacity, 0); }

        /// @brief 可写尾后迭代器（index == capacity，`auto_advance=false` 防止越界）
        iterator end() { return iterator(table, m_capacity, m_capacity, false); }

        /**
         * @brief 按键查找（可写）
         * @param key 要查找的键
         * @return 命中返回指向该槽位的迭代器；未命中返回 end()
         * @details 命中后用 `entry - table` 反算出下标，再以
         *          `auto_advance=false` 构造迭代器 —— 必须关掉自动推进，
         *          否则返回的迭代器可能"跳"到下一个有效槽位，那就不是
         *          用户要找的那个元素了。
         */
        iterator find(const Key& key) {
            Pair* entry = find_slot(key);
            if (entry) {
                size_t idx = static_cast<size_t>(entry - table);
                return iterator(table, m_capacity, idx, false);
            }
            return end();
        }

        /// @brief 只读迭代器：指向第一个有效槽位
        const_iterator begin() const { return const_iterator(table, m_capacity, 0); }

        /// @brief 只读尾后迭代器
        const_iterator end() const { return const_iterator(table, m_capacity, m_capacity, false); }

        /**
         * @brief 按键查找（只读）
         * @param key 要查找的键
         * @return 命中返回指向该槽位的只读迭代器；未命中返回 end()
         */
        const_iterator find(const Key& key) const {
            Pair* entry = find_slot(key);
            if (entry) {
                size_t idx = static_cast<size_t>(entry - table);
                return const_iterator(table, m_capacity, idx, false);
            }
            return end();
        }
    };
}