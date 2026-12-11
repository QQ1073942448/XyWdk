/**
 * @file    CRT.cpp
 * @brief   XyCRT 的 C++ 运行时支撑层：编译器底层符号兜底 + 全局构造函数调度。
 *
 * @details
 * 本文件解决的是“裸机环境里 C++ 到底怎么活下来”的问题。
 * 在 Windows 用户态，C 运行时（CRT）的启动代码会做很多事情：
 * 初始化 CRT、解析命令行、初始化 TLS、注册异常处理、调用全局构造函数……
 * 而在 XyOs 这样的裸机内核/微内核模块里，这些全部不存在，于是编译器生成的
 * 目标文件里会出现一批“无法解析的外部符号”，典型的有：
 *
 * | 符号        | 何时由编译器产生                                        | 本文件的处理方式 |
 * |-------------|---------------------------------------------------------|------------------|
 * | `_fltused`  | 启用浮点指令时（含 printf 的 %f）                        | 定义一个整数标记 |
 * | `atexit`    | 存在带析构函数的全局/静态对象或 `__cxa_atexit` 场景      | 返回 0 的空实现 |
 * | `_purecall` | 关闭 RTTI（/GR-）后仍可能有纯虚函数调用点                | 返回 0 的空实现 |
 * | `_putchar`  | 链接 printf.c 时的唯一输出出口                           | 丢弃字符的空实现 |
 * | 全局构造函数 | 任何非平凡的全局/静态 C++ 对象                          | CallGlobalConstructors() 遍历调用 |
 *
 * 有了本文件，XyOs 各模块就可以在 /GR- /EHs-c- + 无 CRT 的条件下自由使用
 * C++ 的全局对象、静态单例、构造函数等特性，而不需要把代码退化回纯 C 风格。
 *
 * @note 本文件在 x64 下以 C++ 编译（.cpp），但所有导出符号都用 `extern "C"`，
 *       因此 C 代码也能直接调用，不会出现名字修饰不匹配的问题。
 * @copyright MIT License（详见仓库根目录 LICENSE）。
 */

#include "CRT.h"

/* =============================================================================
 * 1. 编译器底层符号兜底
 * =============================================================================
 * 这一节的每个函数都“不做正事”，但它们是链接能否成功的必要条件。
 * 裸机运行时库的价值恰恰体现在这里：把编译器/链接器的隐式假设逐一满足。
 */

extern "C" {

#if defined(_MSC_VER)
    /**
     * @brief 浮点使用标记，告诉 MSVC 链接器“本模块确实用到了浮点”。
     *
     * @details
     * MSVC 会把 `_fltused` 作为“是否已使用浮点”的标志：只要编译单元里出现过
     * 浮点运算（例如 `printf("%f", 1.0)` 或者对 double 的运算），编译器就会
     * 产生一个对 `_fltused` 的外部引用。标准 CRT 在启动时定义它；我们不用 CRT，
     * 就必须自己定义，否则链接阶段会报
     * `LNK2001: 无法解析的外部符号 _fltused`。
     *
     * 这里定义为 0（而不是 1）与 XyOs 既有目标文件保持完全一致：链接器只关心
     * “符号是否存在”，不会读取它的值来改变浮点仿真行为。
     * @note 该符号只对 MSVC 有意义，GCC/Clang 不会引用它，因此用宏隔离。
     */
    int _fltused = 0;
#endif

    /**
     * @brief 注册“退出时回调”的空实现（裸机环境下永远不会退出）。
     *
     * @param[in] func 需要注册的清理函数指针；本实现直接忽略。
     * @return 固定返回 0，表示注册成功（满足编译器的“成功”判断）。
     *
     * @details
     * 只要源码里存在带析构函数的全局/静态对象，MSVC 就会在构造函数所在编译
     * 单元中调用 `atexit(...)` 来登记析构函数。裸机内核没有“进程退出”这一
     * 概念，登记了也永远不会被调用，所以这里只需要：
     *   1. 让符号存在，链接器能找到；
     *   2. 返回 0，让调用方认为登记成功，不会走错误分支。
     *
     * @warning 由此带来的语义差异：全局对象的**析构函数不会被执行**。
     *          内核模块卸载时应显式清理资源，而不要依赖静态对象的析构。
     */
    int atexit(void (*func)(void)) {
        (void)func;
        return 0;
    }

    /**
     * @brief `_putchar` 的默认空实现：printf 产生的字符全部丢弃。
     *
     * @param[in] character 要输出的字符（本实现忽略）。
     * @return 无。
     *
     * @details
     * `printf.c` 只需要一个“字符往哪里去”的出口。为了让本库能够**独立链接**
     * （不依赖任何板级驱动），这里提供一个“黑洞”实现：字符进来就被丢弃。
     *
     * 使用方只要在自己的模块里定义同名强符号 `_putchar`，链接器就会用
     * 你的实现覆盖这里（静态库的成员是按需加载的，本目标文件可能根本不会
     * 被拉进来）。XyOs 各模块正是这样把 printf 重定向到串口/图形日志服务的。
     *
     * @note 显式 `(void)character;` 是为了消除“未使用参数”的编译警告；
     *       在 /W4 或 /WX 的严格构建下这一步是必需的。
     */
    void _putchar(char character) {
        (void)character;
    }

#if defined(_MSC_VER)
    /**
     * @brief 纯虚函数调用（pure virtual call）的兜底处理。
     *
     * @return 固定返回 0。
     *
     * @details
     * 当 C++ 代码通过基类指针调用纯虚函数时（常见于“对象还没构造完就被使用”
     * 或“基类析构后仍在回调”），编译器会生成对 `_purecall` 的调用。
     * 标准 CRT 的默认实现会弹出错误对话框或调用 `abort()`；在内核态既不能弹框，
     * 也不能让 `abort()` 把整个微内核拖死（abort 自身在裸机下也没有实现）。
     *
     * 因此这里选择“静默返回 0”：把一次本应致命的逻辑错误降级为可控行为，
     * 由内核自己的断言机制、日志或后续的异常检测去发现它。
     *
     * @warning 返回 0 之后，调用方通常会继续执行到无效指令或访问无效的 vtable，
     *          所以这**不是**修复，而是把崩溃点从链接期/CRT 内部移到可观测的位置。
     *          调试构建建议配合断言使用。
     * @note CRT.h 中已经声明了本函数；这里补上定义，形成完整的“声明—实现”闭环。
     *       旧版本只声明未实现，一旦编译器真的产生调用点就会链接失败。
     */
    int XYCRT_CDECL _purecall(void) {
        return 0;
    }
#else
    /**
     * @brief Itanium C++ ABI（GCC/Clang）下的纯虚函数兜底。
     *
     * @details
     * 非 MSVC 工具链不会生成 `_purecall`，而是生成对 `__cxa_pure_virtual`
     * 的调用。函数体为空即可：行为与 MSVC 分支保持一致（不终止、不弹框），
     * 让问题在后续执行中暴露出来。
     */
    void __cxa_pure_virtual(void) {
    }
#endif

} /* extern "C" */

/* =============================================================================
 * 2. 全局 C++ 对象构造函数调度器
 * =============================================================================
 * 这是整个文件里最“黑魔法”的一部分，也是裸机 C++ 能正常工作的关键。
 * 核心思想：借用链接器对“按名字排序的区段”的处理规则，把散落在各个目标文件
 * 里的构造函数指针收集成一张连续的函数指针表，然后顺序调用。
 */

/**
 * @brief 构造函数指针类型：无参数、无返回值。
 * @note 使用 `XYCRT_CDECL` 而不是硬编码 `__cdecl`，保证在非 MSVC 平台同样可编译。
 */
typedef void (XYCRT_CDECL* _PVFV)(void);

#if defined(_MSC_VER)

/*
 * 告诉 MSVC 编译器：显式创建两个**只读**区段作为“锚点”。
 * 链接器会把所有名字在 `.CRT$XCA` 与 `.CRT$XCZ` 之间的区段
 * （即 `.CRT$XCB`、`.CRT$XCC` … `.CRT$XCU` … `.CRT$XCY`）
 * 按字母顺序拼接在一起。MSVC 把全局构造函数指针放在 `.CRT$XCU`，
 * 于是它们天然落在两个锚点中间——我们只要遍历这段内存即可。
 */
#pragma section(".CRT$XCA", read)
#pragma section(".CRT$XCZ", read)

/**
 * @brief 构造函数表的“起始锚点”。
 * @note 数组里那个 0 只是占位符，遍历时会跳过空指针，因此不会误调用。
 */
__declspec(allocate(".CRT$XCA")) _PVFV __xc_a[] = { 0 };

/**
 * @brief 构造函数表的“结束锚点”。
 * @note 同样带一个 0 占位符，遍历上界是它的地址，不包含它本身。
 */
__declspec(allocate(".CRT$XCZ")) _PVFV __xc_z[] = { 0 };

#elif defined(__MINGW32__) || defined(__MINGW64__) || (defined(_WIN32) && !defined(_MSC_VER))

/*
 * MinGW-w64（PE/COFF）走的是第三条路：既没有 MSVC 的 `.CRT$XC*`，
 * 也没有 ELF 的 `__init_array_start/end`（那是 GNU ld 的 ELF 链接脚本约定，
 * 在 PE 上根本不存在，直接引用会报 undefined reference）。
 * 它的构造函数表由 ld 的 PE 链接脚本以 `__CTOR_LIST__` / `__CTOR_END__`
 * 两个符号界定，落在 `.ctors` 段里。
 * 同样用 weak 声明：万一换了不提供这两个符号的链接脚本，地址为 0 时安全返回。
 */
extern "C" {
    /**
     * @brief 构造函数表首地址（由 ld 的 PE 链接脚本无条件定义）。
     * @note 表结构是“`-1` 哨兵开头 + 构造函数指针若干 + `0` 结尾”，
     *       **没有**配对的结束符号（PE 链接脚本不提供 `__CTOR_END__`），
     *       所以只能靠结尾的 `0` 判断边界。
     */
    extern _PVFV __CTOR_LIST__[] __attribute__((weak));
}

#else

/*
 * ELF/Mach-O 工具链（GCC/Clang）没有 .CRT$XXX 这套 PE/COFF 约定，
 * 而是使用链接器脚本生成的 `.init_array` 区间。
 * 这里用 weak 声明：如果当前链接脚本（例如裸机/内核专用的 .ld）没有导出
 * 这两个符号，它们的地址就是 0，函数会安全地直接返回。
 */
extern "C" {
    /** @brief 构造函数表起始（由链接器脚本提供，可能不存在）。 */
    extern _PVFV __init_array_start[] __attribute__((weak));
    /** @brief 构造函数表结束（由链接器脚本提供，可能不存在）。 */
    extern _PVFV __init_array_end[] __attribute__((weak));
}

#endif

/**
 * @brief 依次调用所有全局/静态 C++ 对象的构造函数。
 *
 * @return 无。
 *
 * @details
 * **这是裸机 C++ 程序必须手动调用的第一个运行时函数。**
 * 编译器不会自动帮你调用全局对象的构造函数（因为没有任何启动代码），
 * 所以内核/模块入口的第一件事通常就是：
 * @code
 * extern "C" EFI_STATUS DriverEntry(...) {
 *     CallGlobalConstructors();   // 让全局单例、静态对象完成构造
 *     ...
 * }
 * @endcode
 *
 * 实现分三条路径（按工具链的链接器约定区分，不能只分“MSVC / 非 MSVC”）：
 * - **MSVC（PE/COFF）**：从 `__xc_a` 遍历到 `__xc_z`，逐个调用非空指针。
 *   链接器已经把所有 `.CRT$XCU` 条目按字母序排好，因此这里不需要任何排序。
 * - **MinGW-w64（PE/COFF）**：从 `__CTOR_LIST__ + 1` 开始走 `.ctors` 表，
 *   遇到 `0` 结束标记即停（PE 链接脚本不提供配对的结束符号）。
 * - **GCC/Clang（ELF、Mach-O）**：遍历链接器提供的 `__init_array_start` ~
 *   `__init_array_end`。如果链接脚本没有提供这些符号（weak 解析为 0），
 *   函数直接返回，不会崩溃。
 *
 * @note **MinGW 托管程序不需要调用本函数**：它的 CRT 启动代码（`crt2.o`）
 *       已经在 `main` 之前执行过 `.ctors`，再调用一次会造成重复构造。
 *       本函数服务于裸机 / 自定义启动流程（XyOs 即属此类）。
 *
 * @note 本函数**不是**线程安全的：必须在多核/多线程启动之前调用，
 *       否则两个核可能同时重复构造同一个对象。
 * @note 重复调用会导致构造函数被执行多次；XyOs 的约定是“每个模块入口只调用一次”。
 * @warning 构造函数内部不要做任何依赖调度器、堆或中断的动作，
 *          此时运行时环境尚未完全就绪。
 */
extern "C" void CallGlobalConstructors(void) {
#if defined(_MSC_VER)
    _PVFV* pf = __xc_a;

    /* 从起始锚点顺序遍历到结束锚点（不含）。 */
    while (pf < __xc_z) {
        if (*pf != 0) {
            /* pf 指向“函数指针数组元素”，(*pf) 取出函数指针，再调用它。 */
            (*pf)();
        }
        pf++;
    }
#elif defined(__MINGW32__) || defined(__MINGW64__) || (defined(_WIN32) && !defined(_MSC_VER))
    /* PE/COFF：链接器未提供区间符号时 weak 解析为 0，直接返回。 */
    if (__CTOR_LIST__ == 0) {
        return;
    }

    /*
     * 表结构（实测 MinGW-w64 GCC 13.1 / binutils 2.39 的 PE 输出）：
     *   __CTOR_LIST__[0] = -1（旧式 ABI 里这里是条目数量，现代 GCC 用 -1 哨兵）
     *   __CTOR_LIST__[1..n] = 构造函数指针
     *   __CTOR_LIST__[n+1] = 0（结束标记）
     * 因此从 [1] 开始走，遇到 0 或 -1 就停——与 crtbegin.o 的 `__do_global_ctors`
     * 完全一致的遍历约定，不依赖任何“结束符号”。
     */
    for (_PVFV* pf = __CTOR_LIST__ + 1; *pf != 0 && *pf != (_PVFV)-1; ++pf) {
        (*pf)();
    }
#else
    /* 链接器未提供区间符号时，weak 符号地址为 0，直接返回。 */
    if (__init_array_start == 0) {
        return;
    }

    for (_PVFV* pf = __init_array_start; pf < __init_array_end; ++pf) {
        if (*pf != 0) {
            (*pf)();
        }
    }
#endif
}
