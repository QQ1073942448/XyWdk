/**
 * @file Boot_ForwardList.hpp
 * @brief XyOS 内核级单向链表容器（STL forward_list 裸机克隆版，无 prev 指针）
 * @details 与 Boot_List.hpp 的双向链表相比，本容器**每个节点只多一个 next 指针**：
 *          - 双向链表每节点开销 = data + 2 个指针；
 *          - 单向链表每节点开销 = data + 1 个指针。
 *          在 64 位内核里，这相当于每个节点省 8 字节。当内核要挂几万个
 *          小型对象（例如页帧描述符、中断共享链、待回收对象表）时，
 *          省下来的内存可能就是一整个物理页的数量级。
 *
 *          代价是：**没有 O(1) 的向前删除**。单向链表若要删除当前节点，
 *          必须已经持有它的前驱，因此本容器只提供 `pop_front()` 与整体遍历，
 *          刻意不实现 `erase(iterator)` —— 与其给出一个 O(n) 却伪装成
 *          随机访问的接口，不如干脆不提供，逼调用者选择正确的数据结构。
 *
 *          **OOM 策略（本文件最重要的设计决定）**：
 *          内存分配失败时，本容器**返回 false 而不是抛出软件异常**。
 *          这与 list / vector 的"标准 C++ 哲学：OOM 必炸"刻意不同，原因是：
 *          - 单向链表的典型用途是"尽力而为地挂载若干条目"（日志缓冲、
 *            缓存条目、尽力收集的统计信息），少一条并不致命；
 *          - 返回布尔值把"回滚决策权"交给调用者：调用者可以优雅降级、
 *            丢弃本批数据、或继续用已有的条目工作，而不会让整个内核
 *            因为一条可选缓存分配失败而进入 BugCheck。
 *          非法越界访问（空表读 front）仍然抛出 0x2F 软件异常 —— 那是
 *          编程逻辑错误，必须当场暴露。
 * @version 1.1.0
 */

#pragma once

#include "CRT.h"
#include "Boot_Memory.hpp"

/**
 * @brief 触发内核软件异常（由 Stl_Seh.asm 汇编实现的跳板）
 * @param ErrorCode     内核自定义错误码（高 4 位固定为 0xE，标识"内核软件异常"）
 * @param ContainerName 出错容器的实名，便于从崩溃转储里直接定位是谁越界
 * @note 必须用 `extern "C"` 声明：汇编导出的符号没有 C++ 名字修饰，
 *       若按 C++ 规则修饰，链接期会找不到 `?AsmRaiseSoftwareException@@...`。
 */
extern "C" void AsmRaiseSoftwareException(UINT64 ErrorCode, const char* ContainerName);

namespace bstd {

    /**
     * @class forward_list
     * @brief 单向链表容器（仅头部插入/删除，O(1) 头插，O(n) 遍历）
     * @tparam T 元素类型
     * @details **为什么容器不加锁？**
     *          双向链表与 vector 内部带自旋锁，而本容器刻意不带：
     *          单向链表的典型用法是"单核/单线程独占"的挂载表（例如某个
     *          设备对象私有的待处理请求链），调用者天然知道没有并发；
     *          再加一把锁只会让每个节点操作多两次原子事务。
     *          若确实需要跨核并发访问，请由调用者在外层用 spin_lock_guard
     *          包住整段操作 —— 那样的粒度通常也更正确（多步操作需要原子性）。
     * @note 禁用拷贝（隐式删除）：节点是逐个 new 出来的，若允许拷贝，
     *       编译器生成的深拷贝在 OOM 时会陷入"拷到一半失败了怎么办"的
     *       两难，裸机内核里最干脆的做法就是禁止。
     */
    template <typename T>
    class forward_list {
    private:
        /**
         * @struct Node
         * @brief 链表节点：数据 + 单个后继指针
         * @details 节点构造函数用可变参数模板 + 完美转发，使得
         *          `emplace_front(a, b, c)` 能直接把参数转交给 T 的构造函数，
         *          连一次临时对象都不会产生（这是 emplace 系列相对 push 的核心优势）。
         */
        struct Node {
            T data;        ///< 有效载荷
            Node* next;    ///< 指向后继节点，尾节点为 nullptr

            /**
             * @brief 就地构造节点
             * @param n    后继节点指针
             * @param args 转发给 T 的构造函数的参数
             */
            template<typename... Args>
            Node(Node* n, Args&&... args)
                : data(bstd::forward<Args>(args)...), next(n) {}
        };

        Node* m_head;   ///< 头节点指针，nullptr 表示空表

    public:
        /**
         * @class iterator
         * @brief 前向迭代器（只支持 ++，与 std::forward_list 语义一致）
         * @details 单向链表**无法**提供 operator--，这是数据结构本身决定的，
         *          不是实现偷懒。支持范围 for 循环所需的最小接口集：
         *          `!=` / `++` / `*`。
         */
        class iterator {
            Node* ptr;
        public:
            explicit iterator(Node* p) : ptr(p) {}

            /// @brief 前移到下一个节点
            iterator& operator++() { ptr = ptr->next; return *this; }

            /// @brief 迭代器不等比较（范围 for 循环依赖它判断是否到尾部）
            bool operator!=(const iterator& other) const { return ptr != other.ptr; }

            /// @brief 迭代器相等比较
            bool operator==(const iterator& other) const { return ptr == other.ptr; }

            /// @brief 解引用，返回元素的引用（可写）
            T& operator*() { return ptr->data; }

            /// @brief 成员访问
            T* operator->() const { return &ptr->data; }

            /// @brief 取出底层节点指针（供容器内部做 O(1) 定位）
            Node* get_node() const { return ptr; }
        };

        /**
         * @brief 默认构造：空链表
         */
        forward_list() : m_head(nullptr) {}

        /**
         * @brief 析构：释放所有节点
         */
        ~forward_list() { clear(); }

        /**
         * @brief 判断链表是否为空
         * @return true 表示没有任何元素
         */
        bool empty() const { return m_head == nullptr; }

        /**
         * @brief 在链表头部就地构造元素
         * @tparam Args 元素构造函数参数类型
         * @param args 转发给 T 的构造函数的实参
         * @return true  分配成功，元素已插入表头
         * @return false 物理内存耗尽（OOM），链表保持不变
         * @details 失败时链表必须保持**原样**（强异常安全），因此实现顺序是
         *          "先 new 节点，成功后才挂到表头"，绝不允许先改 m_head
         *          再分配 —— 那样一旦分配失败，m_head 就指向了垃圾。
         * @note 这里 `new` 返回 nullptr 而没有走 0x2F 异常，是本容器
         *       刻意的"尽力而为"策略，详见文件头说明。
         */
        template<typename... Args>
        bool emplace_front(Args&&... args) {
            Node* new_node = new Node(m_head, bstd::forward<Args>(args)...);
            if (!new_node) {
                // OOM 时不抛异常，返回 false 给予外部业务优雅回滚的权利
                return false;
            }
            m_head = new_node;
            return true;
        }

        /**
         * @brief 头部压入（左值拷贝）
         * @param value 被拷贝的元素
         * @return 同 emplace_front
         */
        bool push_front(const T& value) { return emplace_front(value); }

        /**
         * @brief 头部压入（右值移动，零拷贝接管临时对象）
         * @param value 被移动的元素
         * @return 同 emplace_front
         */
        bool push_front(T&& value) { return emplace_front(bstd::move(value)); }

        /**
         * @brief 弹出头部元素（空表时静默返回）
         * @details 先保存 next 再 delete 是关键：delete 之后节点的内存
         *          已经归还内核池，再去读它的 next 就是 use-after-free。
         */
        void pop_front() {
            if (!m_head) return;
            Node* temp = m_head;
            m_head = m_head->next;
            delete temp;
        }

        /**
         * @brief 清空链表并归还所有节点内存
         * @details 同样是"先摘下 next，再释放当前节点"的顺序，
         *          否则释放后无法继续遍历。本循环没有递归，
         *          因此几十万节点的链表也不会把内核栈打爆
         *          （递归清空是内核里非常常见的崩溃原因）。
         */
        void clear() {
            while (m_head) {
                Node* temp = m_head;
                m_head = m_head->next;
                delete temp;
            }
        }

        /**
         * @brief 获取头部元素的引用
         * @return 头节点中数据的引用
         * @details 若链表为空则触发 0x2F 软件异常，并上报容器名称。
         *          空表读 front 属于**编程逻辑错误**（不是资源问题），
         *          所以这里走异常而不是返回 false —— 必须当场暴露。
         * @note 异常抛出后本函数不会返回；后面的 `return m_head->data;`
         *       只是为了满足编译器"必须返回值"的语法要求
         *       （汇编跳板对编译器而言不是 noreturn）。
         */
        T& front() {
            if (!m_head) {
                // 【致命逻辑错误】：强行读取空容器，调用外部汇编抛出异常
                AsmRaiseSoftwareException(0xE0000008, "bstd::forward_list");
            }
            return m_head->data;
        }

        /// @brief 返回指向首元素的迭代器
        iterator begin() { return iterator(m_head); }

        /// @brief 返回指向尾后位置的迭代器（nullptr 哨兵）
        iterator end() { return iterator(nullptr); }
    };
}