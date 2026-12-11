/**
 * @file Boot_Memory.hpp
 * @brief XyOS 裸机 C++ 运行时内存基座：基础类型兜底、全局 new/delete 声明、bstd 移动语义与 unique_ptr
 * @details 本文件是整个 bstd 容器族的**最底层**，它解决的问题是：
 *          在这种"没有操作系统、没有 CRT、没有 libstdc++/libc++"的裸机环境里，
 *          C++ 语言本身依赖的那一小撮东西从哪来。
 *
 *          C++ 编译器在生成代码时会**无条件依赖**以下符号，注意是"无条件"：
 *          - `operator new` / `operator new[]` / `operator delete` / `operator delete[]`
 *            —— 任何一次 `new`、`new[]`，甚至容器的内部分配都会调用它们；
 *          - placement new `operator new(size_t, void*)`
 *            —— vector 这类容器用它在已分配内存上原地构造对象；
 *          - 移动语义所需的类型萃取与 `move` / `forward`
 *            —— 没有它们，容器只能实现低效的拷贝语义。
 *          这些东西在标准库里由 libc++/libstdc++ 提供，而裸机镜像里根本没有它们。
 *          所以本文件与 Boot_Memory.cpp **构成了 XyOS 自己的最小 libc++ 底座**。
 *
 *          **为什么要覆盖全局 new/delete，而不是让编译器用默认的？**
 *          默认的 `operator new` 背后是 malloc，而 malloc 又依赖操作系统的堆管理。
 *          在裸机内核里，内存的唯一合法来源是**内核内存池**（由主总线
 *          `g_SysBus->OutMemoryApi` 提供）。因此必须把全局 new/delete 替换成
 *          "走总线、带模块句柄"的版本：
 *          - 分配时自动携带 `g_MyModuleHandle`，内核审计模块能精确记账到是哪个
 *            驱动/模块申请了多少内存，卸载时即可整体回收，避免内核池泄漏；
 *          - 释放时同样是带句柄的归还，内核可以校验"是不是本模块申请的"，
 *            跨模块误释放会被当场抓住，而不是等到某天内存被踩烂才莫名其妙崩溃。
 *
 * @note 本文件位于装载链第 2 步（`xyos_bstd.h`），此时内核类型（UINT32 等）
 *       和 `XyAllocatePool` 都还不存在，所以这里**只做声明、不做实现**，
 *       真正的实现放在 Boot_Memory.cpp 里，那里才会 `#include "xyddk.h"`。
 *       这就是"声明与实现分离"在装载顺序上的必然结果。
 * @version 1.1.0
 */

#pragma once

// =============================================================
// 1. 基础类型与定义（裸机兜底）
//   C++ 标准库头文件（<cstddef>、<cstdint>）在裸机环境不可用，而这些类型
//   又是语言本身（operator new 的签名）所必需的，因此必须自己补一套。
// =============================================================

/**
 * @typedef size_t
 * @brief 无符号尺寸类型（裸机兜底定义）
 * @details 与 x64 的 `unsigned long long` 完全一致，保证与编译器内建
 *          `operator new(size_t)` 的签名匹配。若上层（如 CRT.h 或内核 SDK）
 *          已经定义过同类型的 size_t，C++ 标准允许**相同类型**的 typedef 重复
 *          声明，因此这里不会产生重定义错误。
 */
#if defined(_MSC_VER)
typedef unsigned long long  size_t;
#else
#include <stddef.h>
#endif

/**
 * @typedef ptrdiff_t
 * @brief 带符号的指针差值类型（裸机兜底定义）
 */
#if defined(_MSC_VER)
typedef long long           ptrdiff_t;
#endif

#ifndef PAGE_SIZE
/**
 * @def PAGE_SIZE
 * @brief 物理页大小兜底值（4 KiB）
 * @details x86-64 的标准页大小是 4 KiB。若内核 SDK 已经给出 PAGE_SIZE，
 *          则尊重 SDK 的定义（某些配置可能用 2 MiB 大页，此处不做假设）。
 */
#define PAGE_SIZE 0x1000
#endif

#ifndef ASSERT
/**
 * @def ASSERT(exp)
 * @brief 裸机断言兜底：断言失败即停机
 * @param exp 需要为真的表达式
 * @details 裸机环境下没有 `assert()`、没有 `printf`、没有 abort() 可以调用。
 *          唯一可靠、且不会被优化掉的"最后防线"就是死循环停机：CPU 停在这里，
 *          调试器/内核超时看门狗就能捕获到现场。
 *          若内核 SDK 已经提供 ASSERT 宏（通常会走 BugCheck 并打印调用栈），
 *          则优先使用 SDK 版本 —— 那个版本能给出比死循环多得多的信息。
 */
#define ASSERT(exp) { if (!(exp)) { while(1); } }
#endif

// =============================================================
// 2. C++ 内存操作符声明
//    注意：这里只声明，实现在 Boot_Memory.cpp 中（见文件头说明）。
// =============================================================

/**
 * @struct nothrow_t
 * @brief 不抛出版 new 的标签类型（对应标准库的 std::nothrow_t）
 * @details 标准库用它来区分 `new T` 与 `new (std::nothrow) T`。
 *          前者约定"失败抛 std::bad_alloc"，后者约定"失败返回 nullptr"。
 *          裸机下没有 std::bad_alloc 可以抛，但**标签重载仍需保留**，
 *          否则 `new (bstd::nothrow) T` 这种写法会直接编译不过。
 *          本实现的两种形式行为一致（都返回 nullptr 而不抛），
 *          因为容器层已经统一用"返回布尔值让调用者回滚"的策略处理 OOM。
 */
struct nothrow_t { };

/**
 * @var nothrow
 * @brief nothrow_t 的全局唯一实例（在 Boot_Memory.cpp 中定义）
 */
extern const nothrow_t nothrow;

// -------------------------------------------------------------
// C++17 对齐分配支持：align_val_t
// -------------------------------------------------------------

namespace bstd {
    /**
     * @enum align_val_t
     * @brief C++17 对齐分配标签（对应 std::align_val_t）
     * @details `alignas(64) struct Foo {...};` 这样声明的类型，编译器在调用
     *          `operator new` 时会自动选用 `operator new(size_t, align_val_t)`
     *          这个重载，并把对齐值塞进这个枚举里。
     *
     *          **为什么必须定义在 bstd 命名空间下？**
     *          因为标准要求该类型名为 `std::align_val_t`；我们既然不引入 std，
     *          就必须在自己的命名空间里提供同名同形状的类型，编译器只认
     *          "形状"（一个底层为 size_t 的强类型枚举），不认命名空间。
     *
     *          **为什么底层类型选 size_t（8 字节）而不是 int？**
     *          对齐值可能是 4096（页对齐）甚至更大，32 位装不下。
     */
    enum class align_val_t : size_t {};
}

// --- 标准 new（失败返回 nullptr，不抛异常，由调用方判定） ---
void* operator new(size_t size);
void* operator new[](size_t size);
void* operator new(size_t size, const nothrow_t&);
void* operator new[](size_t size, const nothrow_t&);

// --- 标准 delete ---
void operator delete(void* ptr);
void operator delete[](void* ptr);

// --- C++14 sized deallocation：编译器在知道对象大小时可能选用这两个重载 ---
//     为什么参数里的 size 用不上还要声明？因为不声明的话，MSVC / GCC 会退回到
//     非 sized 版本（能工作），但某些标准库算法（如 std::allocator 内部）会
//     因为"没有 sized delete"而多走一条路径，声明了更贴合标准、也更省一次查表。
void operator delete(void* ptr, size_t size);
void operator delete[](void* ptr, size_t size);

// --- C++17 硬件强对齐 new/delete（支持 alignas 关键字） ---
void* operator new(size_t size, bstd::align_val_t al);
void* operator new[](size_t size, bstd::align_val_t al);
void operator delete(void* ptr, bstd::align_val_t al);
void operator delete[](void* ptr, bstd::align_val_t al);
void operator delete(void* ptr, size_t size, bstd::align_val_t al);

// =============================================================
// 3. Placement New / Delete
//    vector / list / unordered_map 都必须用到它：
//    内存已经由 operator new 一次性拿到，容器的职责只是在这块原始内存上
//    "就地"调用元素的构造函数。
// =============================================================

/**
 * @brief Placement new：在指定的已分配内存上构造对象，不做任何内存分配
 * @param size 被编译器自动填入的对象大小（本实现无用途，故不命名）
 * @param ptr  目标内存地址
 * @return 原样返回 ptr
 * @details 标准要求这个重载必须是 `inline` 且写在头文件里，因为它是纯
 *          "零成本转发"，不能产生任何函数调用开销，否则容器的原地构造
 *          就退化成了普通函数调用。
 * @note 本函数**不会清零**目标内存，也不会检查目标内存是否足够大，
 *       这些责任全部在调用者（容器）身上。
 */
inline void* operator new(size_t, void* ptr) { return ptr; }

/**
 * @brief Placement delete：与 placement new 配对的空实现
 * @details 只有在"构造函数抛异常"时编译器才会调用它来回收。裸机下我们的
 *          构造函数不抛 C++ 异常（走 0x2F 软件异常，是内核层接管而非栈展开），
 *          因此这里什么也不做即可。但它**必须存在**，否则编译器报错。
 */
inline void operator delete(void*, void*) { }

// =============================================================
// 4. bstd 基础模板设施
//    C++ 容器需要的最小类型萃取与完美转发，等价于 <type_traits> + <utility>
// =============================================================

namespace bstd {

    /**
     * @struct remove_reference
     * @brief 去掉类型上的引用修饰（对应 std::remove_reference）
     * @tparam T 任意类型
     * @details 三个特化分别匹配：普通类型、左值引用、右值引用。
     *          容器内部用它把"推导出来的 T&&"还原成"真实的元素类型"，
     *          例如 `template<typename F> void run(F&& f)` 里，F 可能是
     *          `int&`，而真正要存进堆里的是 `int`。
     */
    template<typename T> struct remove_reference { typedef T type; };
    template<typename T> struct remove_reference<T&> { typedef T type; };
    template<typename T> struct remove_reference<T&&> { typedef T type; };

    /**
     * @struct remove_extent
     * @brief 去掉类型上的数组维度（对应 std::remove_extent）
     * @tparam T 任意类型
     * @details `make_unique<int[]>(n)` 需要知道"要 new 的元素类型是 int"，
     *          而模板参数给的是 `int[]`，因此必须剥掉 `[]` 才能写出 `new int[n]`
     *          并凑齐 `delete[]` 的配对语义。
     */
    template <class T> struct remove_extent { typedef T type; };
    template <class T> struct remove_extent<T[]> { typedef T type; };
    template <class T, size_t N> struct remove_extent<T[N]> { typedef T type; };

    /**
     * @struct is_array
     * @brief 判断类型是否为数组类型（对应 std::is_array）
     * @tparam T 任意类型
     * @details 只在本项目内部使用，因此只给出"是/否"两个值即可，
     *          不需要标准库那份庞大的特化列表。
     * @note 这**不是**为了追求标准兼容，而是为了解决一个真实的编译期歧义：
     *       见下方 make_unique 的重载约束说明。
     */
    template <typename T> struct is_array { static const bool value = false; };
    template <typename T> struct is_array<T[]> { static const bool value = true; };
    template <typename T, size_t N> struct is_array<T[N]> { static const bool value = true; };

    /**
     * @struct enable_if
     * @brief 条件启用某个模板重载（对应 std::enable_if）
     * @tparam Cond 条件为真时才有 type 成员
     * @tparam T    被暴露的类型，默认为 void
     * @details 原理是 SFINAE：条件为假时 `enable_if<false, T>` 里根本没有 type
     *          成员，引用它的那个模板重载会被**静默移出重载集合**（不是报错），
     *          于是编译器只在剩下的重载里挑。
     */
    template <bool Cond, typename T = void> struct enable_if { };
    template <typename T> struct enable_if<true, T> { typedef T type; };

    /**
     * @brief 强制转换为右值引用（对应 std::move）
     * @tparam T 推导类型
     * @param t  被转换的对象
     * @return T 去掉引用后的类型的右值引用
     * @details 它**只做类型转换，不做任何数据搬移**，这一点极易被误解。
     *          作用是告诉编译器"这个左值可以被当成临时对象处理"，
     *          从而选中移动构造/移动赋值，实现零拷贝的资源接管。
     * @note 使用 `(T&&)` 形式的 C-style 强制转换而不是 static_cast，
     *       是因为在裸机下我们不想为了一个类型转换把整个 <type_traits>
     *       的依赖链拉进来；两者在此处语义等价。
     */
    template<typename T>
    typename remove_reference<T>::type&& move(T&& t) {
        return (typename remove_reference<T>::type&&)t;
    }

    /**
     * @brief 完美转发（左值版本，对应 std::forward）
     * @tparam T 显式指定的目标类型
     * @param t  被转发的左值
     * @return 保持 T 原本的值类别
     * @details 用于可变参数模板的层层传递（vector::emplace_back → 元素构造函数）。
     *          它保证实参是左值就以左值传递（走拷贝），是右值就以右值传递
     *          （走移动），一个值都不会被多拷一次。
     */
    template<typename T>
    T&& forward(typename remove_reference<T>::type& t) {
        return (T&&)t;
    }

    /**
     * @brief 完美转发（右值版本，对应 std::forward）
     * @tparam T 显式指定的目标类型
     * @param t  被转发的右值
     * @return 保持 T 原本的值类别
     */
    template<typename T>
    T&& forward(typename remove_reference<T>::type&& t) {
        return (T&&)t;
    }

    /**
     * @class unique_ptr
     * @brief 独占所有权的智能指针（标量版，对应 std::unique_ptr<T>）
     * @tparam T 被管理的对象类型
     * @details **为什么裸机内核必须用它，而不是裸指针 + 手工 delete？**
     *          内核代码最怕的就是"错误路径上忘了解放内存"：一个 `if` 分支
     *          return 掉了，后面三处分配全都泄漏。裸机内核跑几天几周不重启，
     *          这种泄漏最终一定把内核池吃干。unique_ptr 把"释放"绑定到
     *          作用域退出，编译器保证任何一条退出路径都会执行析构。
     *
     *          **为什么不实现 shared_ptr？**
     *          引用计数需要原子操作，且 shared_ptr 的控制块本身又要在堆上分配，
     *          在裸机内核里属于"高成本、高不确定性"。内核的内存管理策略是
     *          "谁申请谁负责，跨模块靠内核审计句柄" —— 与 shared_ptr 的
     *          "共享所有权"哲学根本冲突。因此只提供 unique_ptr。
     *
     *          **为什么析构里要判断 `if (ptr)`？**
     *          因为 `delete nullptr` 是合法的 no-op，但我们的 `operator delete`
     *          会走到总线释放函数；虽然那里也有判空，但在容器高频析构路径上
     *          省一次函数调用是划算的。
     */
    template <typename T>
    class unique_ptr {
        T* ptr;   ///< 被独占管理的裸指针，nullptr 表示不持有任何资源
    public:
        using element_type = T;

        /**
         * @brief 构造函数：接管一个已分配的裸指针
         * @param p 要接管的指针，可为 nullptr（表示空智能指针）
         * @note 标记为 explicit，防止裸指针被隐式转换成 unique_ptr
         *       （那会造成所有权来源不明的极难排查的 double free）。
         */
        explicit unique_ptr(T* p = nullptr) : ptr(p) {}

        /**
         * @brief 析构函数：释放所管理的对象
         * @details 标量版使用 `delete`（而非 delete[]），与构造时的 `new T` 严格配对。
         */
        ~unique_ptr() { if (ptr) delete ptr; }

        unique_ptr(const unique_ptr&) = delete;
        unique_ptr& operator=(const unique_ptr&) = delete;

        /**
         * @brief 移动构造：把所有权从 other 转移过来（零开销）
         * @param other 源智能指针，转移后变为空
         * @details 把 other.ptr 置空是本函数的关键一步：只有置空才能保证
         *          other 析构时不会重复 delete 同一块内存。
         */
        unique_ptr(unique_ptr&& other) : ptr(other.ptr) { other.ptr = nullptr; }

        /**
         * @brief 移动赋值：先释放自己原有资源，再接管 other 的资源
         * @param other 源智能指针，转移后变为空
         * @return *this
         * @details 自赋值检查 `this != &other` 不可省：`p = move(p)` 若不加检查，
         *          会先释放自己再接管已经被置空的 other，资源直接丢失。
         */
        unique_ptr& operator=(unique_ptr&& other) {
            if (this != &other) { reset(other.ptr); other.ptr = nullptr; }
            return *this;
        }

        /// @brief 获取裸指针（不转移所有权）
        T* get() const { return ptr; }
        /// @brief 成员访问运算符
        T* operator->() const { return ptr; }
        /// @brief 解引用运算符
        T& operator*() const { return *ptr; }
        /// @brief 布尔转换：判断是否持有对象
        explicit operator bool() const { return ptr != nullptr; }

        /**
         * @brief 重置为新的指针（旧的会被释放）
         * @param p 新的待接管指针，默认为 nullptr 即"清空"
         * @details 实现顺序刻意写成"先保存旧值、再更新成员、最后释放旧值"：
         *          如果先释放再赋值，而 p 恰好就是旧指针，就会释放掉仍在使用
         *          的内存（use-after-free）。
         */
        void reset(T* p = nullptr) {
            T* old = ptr; ptr = p;
            if (old) delete old;
        }

        /**
         * @brief 放弃所有权并返回裸指针（调用者负责释放）
         * @return 原持有的裸指针，本对象变为空
         * @details 用于把资源移交给内核 API（例如注册一个回调上下文，
         *          生命周期改由内核托管）。
         */
        T* release() { T* tmp = ptr; ptr = nullptr; return tmp; }
    };

    /**
     * @class unique_ptr<T[]>
     * @brief 独占所有权的智能指针（数组特化版，对应 std::unique_ptr<T[]>）
     * @tparam T 数组元素类型
     * @details 与标量版的唯一区别有两点，但都是致命的：
     *          1. 析构用 `delete[]`，否则只有第一个元素的析构函数被调用，
     *             其余元素泄漏（对非平凡析构类型而言就是灾难）；
     *          2. 提供 `operator[]` 做下标访问，语义上"本指针指向的是一个数组"。
     * @note 数组特化版刻意**不暴露** `operator*` / `operator->`，
     *       因为对数组做单元素解引用在语义上是错的，标准库同样禁止。
     */
    template <typename T>
    class unique_ptr<T[]> {
        T* ptr;
    public:
        explicit unique_ptr(T* p = nullptr) : ptr(p) {}
        ~unique_ptr() { if (ptr) delete[] ptr; }

        unique_ptr(const unique_ptr&) = delete;
        unique_ptr& operator=(const unique_ptr&) = delete;

        unique_ptr(unique_ptr&& other) : ptr(other.ptr) { other.ptr = nullptr; }

        unique_ptr& operator=(unique_ptr&& other) {
            if (this != &other) { reset(other.ptr); other.ptr = nullptr; }
            return *this;
        }

        /// @brief 下标访问（不做边界检查，与标准库一致；需要检查请用 vector::at）
        T& operator[](size_t i) const { return ptr[i]; }

        /// @brief 重置为新的数组指针（旧的数组会被 delete[]）
        void reset(T* p = nullptr) {
            T* old = ptr; ptr = p;
            if (old) delete[] old;
        }

        /// @brief 放弃所有权并返回数组裸指针
        T* release() { T* tmp = ptr; ptr = nullptr; return tmp; }
    };

    /**
     * @brief 创建并构造单个对象的 unique_ptr（对应 std::make_unique）
     * @tparam T    要构造的类型
     * @tparam Args 构造函数参数类型（由实参自动推导）
     * @param args  转发给 T 的构造函数的实参
     * @return 持有新对象的 unique_ptr
     * @details 相比 `unique_ptr<T>(new T(...))`，本函数有两个好处：
     *          - **不会泄漏**：如果 T 的构造函数抛出，new 出来的内存会被编译器
     *            自动回收（这是标准制定 make_unique 的重要原因）；
     *          - **类型推导**：不需要两次写出类型名。
     * @warning 裸机下 T 的构造函数不应抛 C++ 异常（我们的容器走 0x2F 软件异常），
     *          因此第二条理由在此处主要是代码整洁。
     *
     * @note 第二个模板参数是本函数**必须**的约束，不是装饰。
     *       没有它时，`make_unique<int[]>(10)` 会同时匹配本重载
     *       （T=int[]，Args=int）和下面的数组重载，而可变参数版本是更精确的
     *       匹配，于是编译器会去实例化 `new int[][...]` 并报 C3074
     *       "无法使用带圆括号的初始值设定项初始化数组"。
     *       加上 `!is_array<T>` 约束后，T 为数组类型时本重载被 SFINAE 移出，
     *       只剩数组重载可用，行为与 std::make_unique 完全一致。
     */
    template <typename T, typename... Args>
    typename enable_if<!is_array<T>::value, unique_ptr<T>>::type
    make_unique(Args&&... args) {
        return unique_ptr<T>(new T(bstd::forward<Args>(args)...));
    }

    /**
     * @brief 创建动态数组的 unique_ptr（对应 std::make_unique 的数组版）
     * @tparam T    数组元素类型（通常写 `int[]`）
     * @param size  元素个数
     * @return 持有新数组的 unique_ptr
     * @details 用 `new ElemType[size]()` 里的那对圆括号做**值初始化**，
     *          保证数组每个元素都被清零。裸机内核里"忘记初始化"是高频 bug，
     *          这个括号是有意为之，不是笔误。
     *
     * @note `is_array<T>` 约束的作用与上一个重载的 `!is_array<T>` 互补：
     *       两者把"标量版"和"数组版"划成互不相交的两个集合，
     *       从根上消除重载歧义（与 std::make_unique 的两条约束一一对应）。
     */
    template <typename T>
    typename enable_if<is_array<T>::value, unique_ptr<T>>::type
    make_unique(size_t size) {
        typedef typename remove_extent<T>::type ElemType;
        return unique_ptr<T>(new ElemType[size]());
    }
}
