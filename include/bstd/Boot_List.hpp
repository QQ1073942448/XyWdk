/**
 * @file Boot_List.hpp
 * @brief XyOS 内核级双向链表容器（STL list 裸机克隆版）
 * @details 双向链表解决的是 vector 解决不了的两个问题：
 *          1. **任意位置 O(1) 插入/删除**（只要已持有所在位置的迭代器）；
 *          2. **插入不会让其它元素的地址失效**：vector 扩容会把所有元素搬到
 *             新内存，任何已保存的元素指针/引用瞬间变成野指针。内核里若把
 *             某个容器元素的地址注册进了硬件（DMA 描述符、等待队列），
 *             vector 的这种特性就是致命 bug 源。list 的节点地址终生不变。
 *
 *          **代价**：每节点两个指针（16 字节）的额外开销，且节点分散在内核池里，
 *          遍历时的缓存局部性远不如 vector。因此选型原则是：
 *          "以遍历为主 → vector；以增删为主、或需要地址稳定 → list"。
 *
 *          **OOM 策略（严格遵循 C++ 标准哲学）**：
 *          内存分配失败时**绝不静默失败**，直接抛出 0x2F 软件异常。
 *          理由：链表节点的插入是"要么完整成功、要么根本不发生"的操作，
 *          调用者拿到一个失败的布尔值往往也不知道该回滚什么；而内核里
 *          "以为插进去了其实没插"是会导致对象泄漏、引用计数不平衡的隐患。
 *          因此本容器选择"当场炸给内核看"，由 `kernel_try` / `kernel_except`
 *          统一接管并转储现场（容器实名会一路带到崩溃报告里）。
 *          业务代码若不包 SEH 护甲，内核将无情触发 BugCheck —— 这是刻意的：
 *          内存耗尽在内核里本来就该是一次明确的、可诊断的失败。
 *
 *          注意与 Boot_ForwardList.hpp 的**策略差异**：那里 OOM 返回 false，
 *          因为单向链表的典型用途是"尽力而为的缓存/收集表"，少一条不影响
 *          正确性。两处策略不同是有意的，不要"统一"掉。
 * @version 1.2.0
 */

#pragma once
#include "CRT.h"
#include "Boot_Memory.hpp"

/**
 * @brief 触发内核软件异常（由 Stl_Seh.asm 汇编实现的跳板）
 * @param ErrorCode     内核自定义错误码
 * @param ContainerName 出错容器的实名，崩溃转储里可直接看到
 */
extern "C" void AsmRaiseSoftwareException(UINT64 ErrorCode, const char* ContainerName);

namespace bstd {

    /**
     * @class list
     * @brief 双向链表容器（head/tail 双游标 + 节点计数）
     * @tparam T 元素类型
     * @details 结构示意：
     *          @verbatim
     *          nullptr <-[prev] Node <-[prev] Node <-[prev] Node [next]-> nullptr
     *                     ^ m_head                        ^ m_tail
     *          @endverbatim
     *          保存 m_tail 的意义：让 push_back 与 back() 都是 O(1)。
     *          若只存 m_head，每次尾插都要遍历整条链，N 次尾插就是 O(N^2)。
     * @note 本容器**不加锁**，与 vector 不同。原因是链表的典型用法是
     *       "单个对象私有的挂载表"；若需要并发，请在调用者层面用
     *       spin_lock_guard 包住整段多步操作（这样粒度才正确）。
     */
    template <typename T>
    class list {
    private:
        /**
         * @struct Node
         * @brief 链表节点：数据 + 前驱 + 后继
         * @details 构造函数用可变参数模板做完美转发，支持 `emplace` 系列
         *          直接在节点里构造元素，不产生临时对象。
         */
        struct Node {
            T data;        ///< 有效载荷
            Node* prev;    ///< 前驱指针，头节点为 nullptr
            Node* next;    ///< 后继指针，尾节点为 nullptr

            /**
             * @brief 就地构造节点
             * @param p    前驱节点指针
             * @param n    后继节点指针
             * @param args 转发给 T 的构造函数的参数
             */
            template<typename... Args>
            Node(Node* p, Node* n, Args&&... args)
                : data(bstd::forward<Args>(args)...), prev(p), next(n) {}
        };

        Node* m_head;   ///< 头节点，nullptr 表示空表
        Node* m_tail;   ///< 尾节点，nullptr 表示空表
        size_t m_size;  ///< 当前元素个数（维护它是为了让 size() / empty() 都是 O(1)）

    public:
        /**
         * @class iterator
         * @brief 双向迭代器（支持 ++ 与 --）
         * @details 只实现前置自增/自减，不实现后置版本：后置版本要额外构造
         *          一个临时迭代器对象返回，在内核热路径上没有意义
         *          （范围 for 循环只会用到前置版本）。
         */
        class iterator {
            Node* ptr;
        public:
            explicit iterator(Node* p) : ptr(p) {}

            /// @brief 前移到下一个节点
            iterator& operator++() { ptr = ptr->next; return *this; }

            /// @brief 后移到前一个节点（双向链表相对单向链表的核心优势）
            iterator& operator--() { ptr = ptr->prev; return *this; }

            /// @brief 不等比较（范围 for 循环判尾依赖它）
            bool operator!=(const iterator& other) const { return ptr != other.ptr; }

            /// @brief 相等比较
            bool operator==(const iterator& other) const { return ptr == other.ptr; }

            /// @brief 解引用，返回元素引用
            T& operator*() { return ptr->data; }

            /// @brief 成员访问
            T* operator->() { return &ptr->data; }

            /// @brief 取出底层节点指针（供容器内部 O(1) 定位）
            Node* get_node() const { return ptr; }
        };

        /// @brief 默认构造：空链表
        list() : m_head(nullptr), m_tail(nullptr), m_size(0) {}

        /// @brief 析构：释放所有节点
        ~list() { clear(); }

        // 禁用拷贝：内核资源不应被隐式整体复制
        // （真要复制请显式遍历 + push_back，那样代码里能看见每一处分配）
        list(const list&) = delete;
        list& operator=(const list&) = delete;

        /**
         * @brief 移动构造：接管源链表的全部节点（O(1)，不搬数据）
         * @param other 源链表，转移后变为空表
         * @details 只交换三个游标。节点地址完全不变，因此之前发出去的
         *          元素指针/迭代器**依然有效**（这点与 vector 的移动不同，
         *          vector 移动后老容器虽然不拥有内存，但指针还指向同一块）。
         */
        list(list&& other) noexcept : m_head(other.m_head), m_tail(other.m_tail), m_size(other.m_size) {
            other.m_head = other.m_tail = nullptr;
            other.m_size = 0;
        }

        /// @brief 返回元素个数（O(1)）
        size_t size() const { return m_size; }

        /// @brief 判断链表是否为空（O(1)）
        bool empty() const { return m_size == 0; }

        /**
         * @brief 压入元素到链表尾部（左值拷贝）
         * @param value 欲压入的元素
         * @note 若物理内存耗尽，触发 0xE0000008 软件异常。调用方需自行配置 SEH 处理。
         */
        void push_back(const T& value) { emplace_back(value); }

        /**
         * @brief 压入元素到链表尾部（右值移动）
         * @param value 欲压入的元素
         * @note 若物理内存耗尽，触发 0xE0000008 软件异常。
         */
        void push_back(T&& value) { emplace_back(bstd::move(value)); }

        /**
         * @brief 就地构造元素到链表尾部
         * @tparam Args 元素构造函数参数类型
         * @param args 转发给 T 的构造函数的实参
         * @details 遵循 C++ 标准哲学：拒绝静默失败。OOM 时抛异常，业务代码不包 try 就死。
         *          挂链顺序：
         *          ① 先 new 出节点（失败就抛，此时链表完全没被修改）；
         *          ② 若原本有尾节点，把它的 next 指向新节点；否则新节点就是头；
         *          ③ 更新 m_tail 与 m_size。
         *          这个顺序保证任何一步失败都不会留下"半个节点"。
         */
        template<typename... Args>
        void emplace_back(Args&&... args) {
            Node* new_node = new Node(m_tail, nullptr, bstd::forward<Args>(args)...);
            if (!new_node) {
                AsmRaiseSoftwareException(0xE0000008, "bstd::list::emplace_back OOM");
            }

            if (m_tail) {
                m_tail->next = new_node;
            }
            else {
                m_head = new_node;
            }
            m_tail = new_node;
            m_size++;
        }

        /**
         * @brief 压入元素到链表头部（左值拷贝）
         * @param value 欲压入的元素
         * @note 若物理内存耗尽，触发 0xE0000008 软件异常。
         */
        void push_front(const T& value) { emplace_front(value); }

        /**
         * @brief 就地构造元素到链表头部
         * @tparam Args 元素构造函数参数类型
         * @param args 转发给 T 的构造函数的实参
         * @details 内存耗尽引发 OOM 异常。挂链顺序与 emplace_back 对称。
         */
        template<typename... Args>
        void emplace_front(Args&&... args) {
            Node* new_node = new Node(nullptr, m_head, bstd::forward<Args>(args)...);
            if (!new_node) {
                AsmRaiseSoftwareException(0xE0000008, "bstd::list::emplace_front OOM");
            }

            if (m_head) {
                m_head->prev = new_node;
            }
            else {
                m_tail = new_node;
            }
            m_head = new_node;
            m_size++;
        }

        /**
         * @brief 在指定迭代器位置之前插入元素（左值拷贝）
         * @param pos 目标迭代器位置
         * @param value 要插入的元素
         * @return iterator 指向新元素的迭代器
         * @note OOM 时直接抛出软件异常，绝不返回 end()。
         */
        iterator insert(iterator pos, const T& value) {
            return emplace(pos, value);
        }

        /**
         * @brief 在指定迭代器位置之前插入元素（右值移动）
         * @param pos 目标迭代器位置
         * @param value 要插入的元素
         * @return iterator 指向新元素的迭代器
         */
        iterator insert(iterator pos, T&& value) {
            return emplace(pos, bstd::move(value));
        }

        /**
         * @brief 在指定迭代器位置之前就地构造元素
         * @param pos 目标迭代器位置（新元素会插在它**前面**，与 STL 语义一致）
         * @param args 传递给元素构造函数的参数
         * @return iterator 返回指向新构造元素的迭代器
         * @details 分三种情况处理：
         *          - `pos == end()`（即 nullptr）：退化为尾部追加；
         *          - `pos` 指向当前头节点：退化为头部压入；
         *          - 其余：真正的中间插入，需要同时改前驱的 next 与后继的 prev。
         *          两个退化分支不是优化，而是**正确性需要**：中间插入的代码
         *          会直接解引用 `curr->prev`，而上面两种情况下 prev 是 nullptr。
         * @note 若内存分配失败，直接调用底层汇编抛出 0xE0000008 (OOM) 异常。
         */
        template<typename... Args>
        iterator emplace(iterator pos, Args&&... args) {
            Node* curr = pos.get_node();

            // 情况 1：迭代器指向 end()，退化为尾部追加
            if (!curr) {
                emplace_back(bstd::forward<Args>(args)...);
                return iterator(m_tail);
            }

            // 情况 2：迭代器指向 begin()，退化为头部压入
            if (curr == m_head) {
                emplace_front(bstd::forward<Args>(args)...);
                return iterator(m_head);
            }

            // 情况 3：正常中间插入
            Node* prev_node = curr->prev;
            Node* new_node = new Node(prev_node, curr, bstd::forward<Args>(args)...);

            if (!new_node) {
                // 遵循标准 C++：引发内核软件异常打断执行流，交由外部 kernel_except 接管
                AsmRaiseSoftwareException(0xE0000008, "bstd::list::emplace OOM");
            }

            prev_node->next = new_node;
            curr->prev = new_node;
            m_size++;

            return iterator(new_node);
        }

        /**
         * @brief 弹出尾部元素（空表时静默返回）
         * @details 顺序：先摘下尾节点并把 m_tail 前移，再修好新尾的 next，
         *          最后才 delete 旧节点。若先 delete，就再也拿不到它的 prev 了。
         */
        void pop_back() {
            if (!m_tail) return;
            Node* to_delete = m_tail;
            m_tail = m_tail->prev;
            if (m_tail) m_tail->next = nullptr;
            else m_head = nullptr;   // 链表变空，头尾必须同时归零

            delete to_delete;
            m_size--;
        }

        /**
         * @brief 弹出头部元素（空表时静默返回）
         * @details 与 pop_back 完全对称。
         */
        void pop_front() {
            if (!m_head) return;
            Node* to_delete = m_head;
            m_head = m_head->next;
            if (m_head) m_head->prev = nullptr;
            else m_tail = nullptr;   // 链表变空，头尾必须同时归零

            delete to_delete;
            m_size--;
        }

        /**
         * @brief 按迭代器擦除指定元素（O(1)，无需遍历）
         * @param pos 指向要擦除元素的迭代器
         * @return iterator 返回被擦除元素的下一个元素的迭代器（可能是 end()）
         * @details 这是链表相对 vector 的核心优势：只要拿到迭代器，删除就是
         *          常数时间，且**其它元素的地址完全不受影响**。
         *          实现顺序刻意先保存 next/prev，再改邻居指针，最后才 delete：
         *          因为 delete 之后节点内存已归还，再读它的 next 就是 use-after-free。
         * @note 传入 end()（nullptr）时安全返回 end()，不崩溃。
         */
        iterator erase(iterator pos) {
            Node* curr = pos.get_node();
            if (!curr) return end();

            Node* next_node = curr->next;
            Node* prev_node = curr->prev;

            if (prev_node) prev_node->next = next_node;
            else m_head = next_node;      // 删的是头节点

            if (next_node) next_node->prev = prev_node;
            else m_tail = prev_node;      // 删的是尾节点

            delete curr;
            m_size--;
            return iterator(next_node);
        }

        /**
         * @brief 清空链表并归还所有节点内存
         * @details 用 while 循环而不是递归：递归清空在几万节点的链表上
         *          会直接把内核栈打爆（内核栈通常只有几页）。
         */
        void clear() {
            while (m_head) {
                Node* temp = m_head;
                m_head = m_head->next;
                delete temp;
            }
            m_tail = nullptr;
            m_size = 0;
        }

        /**
         * @brief 获取头部元素的引用
         * @return 头节点数据的引用
         * @details 空表强读引发致命越界，抛出 0xE0000008 软件异常交由内核审计。
         * @note 抛出后不会返回；末尾的 return 只为满足编译器语法要求。
         */
        T& front() {
            if (!m_head) {
                AsmRaiseSoftwareException(0xE0000008, "bstd::list::front EMPTY_READ");
            }
            return m_head->data;
        }

        /**
         * @brief 获取尾部元素的引用
         * @return 尾节点数据的引用
         * @details 空表强读引发致命越界，抛出 0xE0000008 软件异常交由内核审计。
         */
        T& back() {
            if (!m_tail) {
                AsmRaiseSoftwareException(0xE0000008, "bstd::list::back EMPTY_READ");
            }
            return m_tail->data;
        }

        /// @brief 指向首元素的迭代器
        iterator begin() { return iterator(m_head); }

        /// @brief 尾后迭代器（nullptr 哨兵）
        iterator end() { return iterator(nullptr); }
    };
}