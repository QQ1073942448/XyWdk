/**
 * @file    CRT.h
 * @brief   XyOs 裸机 C 运行时（XyCRT）公共接口头文件。
 *
 * @details
 * 本文件是 XyOs 项目“裸机 C 运行时库”（C_Runtime）对外的唯一入口。
 * 它对外提供的不只是几个函数声明，而是一整套“没有操作系统也能跑”的 C 运行环境：
 *
 * - **内存/字符串层**：memset / memcpy / memmove / memcmp / strlen / strcmp /
 *   strncmp / strcpy / strncpy / strstr / strchr。
 *   在 MSVC + x64 下由 `Asm.asm`（MASM 手写汇编）提供，目的是绕开编译器对这些
 *   函数的内建展开（intrinsic）与 CRT 依赖；其它工具链下由 `MemPortable.c`
 *   提供语义完全一致的 C 后备实现。
 * - **格式化输出层**：printf_ / sprintf_ / snprintf_ / vprintf_ / vsnprintf_ /
 *   fctprintf（由 `printf.c` 提供）。它们全部以 `_putchar` 或用户回调作为唯一
 *   输出出口，不依赖任何设备驱动，因此既能打印到串口，也能打印到帧缓冲、
 *   调试端口或纯内存缓冲区。
 * - **C++ 运行时支撑层**：CallGlobalConstructors() / atexit() / _purecall()
 *   （由 `CRT.cpp` 提供），使 C++ 的全局对象构造、纯虚函数误调用等行为在裸机
 *   环境下有确定性的兜底，而不是变成一个无法解析的外部符号（LNK2001）。
 *
 * @par 设计约束（为什么必须这么做）
 * - 不发起任何系统调用，不使用堆（malloc/free 不属于本库），不使用 TLS；
 * - 只依赖 CPU 指令与编译器自带的 freestanding 头文件（stddef.h / stdarg.h 等），
 *   因此可以在 UEFI 内核态、微内核服务进程、甚至完全无 OS 的环境里运行；
 * - 所有符号均使用 C 链接（extern "C"），既能被 C 直接调用，也能被 C++ 调用，
 *   避免 C++ 名字修饰导致的链接不匹配。
 *
 * @par 与 XyOs 的关系
 * XyOs 是构建在 UEFI/EDK2 之上的微内核，各组件（xyoskrnl、memory、guilog、
 * Scheduler、IpcMgr 等）最终被编译成独立的 .efi 模块。这些模块在各自的 .inf 中
 * 把本库的头文件目录（本仓库的 `bin/include`）加入包含路径，并把
 * `bin/C_Runtime.lib` 加入 DLINK_FLAGS，于是在完全没有 Windows CRT 的前提下
 * 依然可以使用标准 C 的内存、字符串与格式化输出能力。
 *
 * @par 给其它裸内核复用
 * 本库本质上是一个“纯 C 运行时”：既不绑定 XyOs，也不绑定 UEFI。任何裸内核只要
 * 自己实现 `_putchar`（决定字符往哪里输出）并在启动阶段调用一次
 * `CallGlobalConstructors()`，就能直接链接本库。详见 README.md 的“移植指南”。
 *
 * @note 全项目源文件统一采用 **UTF-8 with BOM（带签名 UTF-8）+ CRLF** 编码，
 *       以保证 MSVC、MASM 和 GCC/Clang 都能正确解析中文注释。
 *       唯一例外是 `Asm.asm`：ml64.exe 不跳过 BOM，会把开头 3 个字节当成代码
 *       并报 `error A2044: invalid character in file`，因此该文件必须保存为
 *       **UTF-8 无 BOM**。
 * @copyright MIT License（见仓库根目录 LICENSE）。printf 部分衍生自
 *            Marco Paland 的 tiny printf（MIT），其原始版权声明保留在
 *            printf.h 与 printf.c 文件头部。
 */

#ifndef _CRT_H_
#define _CRT_H_

/* -----------------------------------------------------------------------------
 * 版本信息：供内核在启动日志中打印，也方便其它裸内核核对 ABI 版本。
 * -------------------------------------------------------------------------- */
/** @brief 主版本号，不兼容的接口变更时递增。 */
#define XYCRT_VERSION_MAJOR 1
/** @brief 次版本号，新增向后兼容的功能时递增。 */
#define XYCRT_VERSION_MINOR 0
/** @brief 修订号，仅做缺陷修复时递增。 */
#define XYCRT_VERSION_PATCH 0
/** @brief 完整版本字符串，可直接用于 printf("XyCRT %s", XYCRT_VERSION_STRING)。 */
#define XYCRT_VERSION_STRING "1.0.0"

/* -----------------------------------------------------------------------------
 * size_t 的定义策略
 * MSVC 下沿用历史上的 `unsigned __int64`，保持与既有 XyOs 目标文件完全一致的
 * 类型（x64 下等价于 unsigned long long，不会引入 ABI 变化）；
 * 其它编译器（GCC/Clang，尤其是 Linux/ELF 目标）下直接使用编译器自带的
 * <stddef.h>，否则 `unsigned __int64` 这种 MSVC 扩展语法根本无法通过编译。
 * -------------------------------------------------------------------------- */
#if defined(_MSC_VER)
typedef unsigned __int64 size_t;
#else
#include <stddef.h>
#endif

/* printf.c / printf.h 提供格式化输出层（下文会再次包含，靠头文件卫士去重）。 */
#include "printf.h"

/* -----------------------------------------------------------------------------
 * 调用约定宏
 * MSVC / MinGW 下 __cdecl 与 __int64 是真实存在的关键字；在 Linux/ELF 等平台上
 * 这些关键字不存在（x86-64 System V ABI 只有一种整数调用约定），因此定义为空，
 * 保证同一份头文件可以跨平台编译。
 * -------------------------------------------------------------------------- */
#if defined(_MSC_VER) || defined(__MINGW32__)
/** @brief 显式声明 cdecl 调用约定，保证与 MSVC CRT 生成的调用方一致。 */
#define XYCRT_CDECL __cdecl
#else
/** @brief 非 MSVC 平台：System V ABI 只有一种整数调用约定，宏展开为空。 */
#define XYCRT_CDECL
#endif

#ifdef __cplusplus
extern "C" {
#endif

    /* =========================================================================
     * 1. 基础内存与字符串操作（由 Asm.asm 汇编提供；非 MSVC 由 MemPortable.c 提供）
     * =========================================================================
     * 为什么这一层要用汇编实现（而不是写 C 循环）：
     * 1) MSVC 在 /O2 下会把 "逐字节写入" 的 C 循环识别成 memset/memcpy 的
     *    “惯用模式”并替换成对 memset/memcpy 的调用 —— 如果我们自己就是
     *    memset/memcpy 的提供者，就会形成无限递归。汇编实现不存在这个问题。
     * 2) MSVC 还可能直接把用户的 memset 调用内建展开（intrinsic），
     *    导致我们的实现根本不会被调用，行为不可控；汇编符号是“真实存在”的。
     * 3) `rep stosb / rep movsb / repe cmpsb` 由 CPU 硬件实现，
     *    在裸机环境下比逐字节循环快得多，且无需任何运行时支持。
     * 4) 链接器在处理 UEFI/内核镜像时可能会合成对 memset/memcpy 的隐式调用，
     *    这些符号必须存在，否则整个镜像链接失败。
     */

    /**
     * @brief 用指定字节填充一段内存。
     * @param[out] dst 目标内存的首地址，必须至少可写 @p n 字节。
     * @param[in]  c   填充值；函数只使用它的低 8 位（与标准 C 语义一致）。
     * @param[in]  n   要填充的字节数。
     * @return 返回 @p dst 本身，便于链式调用或作为表达式使用。
     * @note 实现见 Asm.asm：`rep stosb` 硬件批量填充，并显式保存/恢复 RDI，
     *       因为 x64 ABI 中 RDI 属于非易失寄存器（callee-saved）。
     */
    void* memset(void* dst, int c, size_t n);

    /**
     * @brief 从源内存复制一段字节到目标内存（区域不允许重叠）。
     * @param[out] dst 目标地址。
     * @param[in]  src 源地址（只读）。
     * @param[in]  n   要复制的字节数。
     * @return 返回 @p dst 本身。
     * @warning 本函数不检查重叠；如需处理重叠区域请使用 memmove()。
     * @note 实现见 Asm.asm：`rep movsb`，同时保存/恢复 RDI、RSI 两个非易失寄存器。
     */
    void* memcpy(void* dst, const void* src, size_t n);

    /**
     * @brief 复制一段内存，允许源区域与目标区域重叠。
     * @param[out] dst 目标地址。
     * @param[in]  src 源地址（只读）。
     * @param[in]  n   要复制的字节数。
     * @return 返回 @p dst 本身。
     * @note 实现见 Asm.asm：先判断方向——
     *       - `dst <= src` 或两区域不重叠：使用 `cld` + 正向 `rep movsb`；
     *       - `dst` 落在 `(src, src + n)` 区间内：改为从尾部向前复制
     *         （`std` + 反向 `rep movsb`），复制完立即 `cld` 恢复方向标志，
     *         因为 x64 ABI 要求函数返回时 DF 必须为 0，否则调用方的字符串
     *         指令会“倒着走”，这是汇编实现里最容易踩的坑。
     */
    void* memmove(void* dst, const void* src, size_t n);

    /**
     * @brief 按无符号字节比较两块内存。
     * @param[in] s1 第一块内存。
     * @param[in] s2 第二块内存。
     * @param[in] n  最多比较的字节数。
     * @return 相等返回 0；否则返回第一个不同字节的差值
     *         （>0 表示 @p s1 的字节更大，<0 表示更小）。
     * @note 实现见 Asm.asm：`repe cmpsb` 硬件比较，结束后回退一个字节读取差异值，
     *       保证返回值与标准 C 的“符号 + 差值”语义一致。
     */
    int memcmp(const void* s1, const void* s2, size_t n);

    /**
     * @brief 计算以 NUL 结尾的字符串长度。
     * @param[in] s 字符串指针，必须指向可读内存且以 '\0' 结尾。
     * @return 不含结尾 '\0' 的字符个数。
     * @note 实现见 Asm.asm：`repne scasb` 让 CPU 扫描到 '\0'，
     *       再用 `-2 - rcx` 反推出长度，避免逐字节循环。
     */
    size_t strlen(const char* s);

    /**
     * @brief 比较两个以 NUL 结尾的字符串。
     * @param[in] s1 第一个字符串。
     * @param[in] s2 第二个字符串。
     * @return 完全相同时返回 0；否则返回首个不同字符的差值。
     * @note 实现见 Asm.asm：逐字节比较，遇到 '\0' 或差异即退出。
     */
    int strcmp(const char* s1, const char* s2);

    /**
     * @brief 比较两个字符串的前 @p n 个字符。
     * @param[in] s1 第一个字符串。
     * @param[in] s2 第二个字符串。
     * @param[in] n  最多比较的字符数；为 0 时直接返回“相等”。
     * @return 前 @p n 个字符完全相同返回 0；否则返回首个不同字符的差值。
     * @note 实现见 Asm.asm。该符号是 XyOs 内核模块导出表的一部分，
     *       保证内核与驱动在禁用 CRT 后依然可以比较定长字符串。
     */
    int strncmp(const char* s1, const char* s2, size_t n);

    /**
     * @brief 把 @p src 复制到 @p dest，包含结尾的 '\0'。
     * @param[out] dest 目标缓冲区，必须足够大（本函数不做边界检查）。
     * @param[in]  src  源字符串。
     * @return 返回 @p dest 的起始地址。
     * @warning 目标缓冲区必须能容纳 `strlen(src) + 1` 个字节，
     *          否则会越界写入——裸机内核里通常表现为页错误（#PF）或静默破坏数据。
     */
    char* strcpy(char* dest, const char* src);

    /**
     * @brief 最多把 @p n 个字符从 @p src 复制到 @p dest。
     * @param[out] dest 目标缓冲区，必须至少有 @p n 个字节的可写空间。
     * @param[in]  src  源字符串。
     * @param[in]  n    最多写入 @p dest 的字节数。
     * @return 返回 @p dest 的起始地址。
     * @note 若 `strlen(src) < n`，@p dest 剩余部分会被 '\0' 填满（共写 n 字节）；
     *       若 `strlen(src) >= n`，则**不会**写入结尾 '\0'，调用方需自行补齐。
     * @warning 也正因如此，本函数不保证结果以 '\0' 结尾，是内核里常见的
     *          “字符串少一个结束符”事故来源；写入外部可控数据时请显式补 '\0'。
     */
    char* strncpy(char* dest, const char* src, size_t n);

    /**
     * @brief 在字符串中查找子串首次出现的位置。
     * @param[in] str    被搜索的字符串。
     * @param[in] substr 要查找的子串；空串时直接返回 @p str。
     * @return 找到时返回指向首次匹配位置的指针；未找到返回 NULL。
     * @note 实现见 Asm.asm：外层循环比较首字符，命中后进入内层循环逐字符确认，
     *       失配则回溯到外层循环的下一个候选位置。
     */
    char* strstr(const char* str, const char* substr);

    /**
     * @brief 在字符串中查找某个字符首次出现的位置。
     * @param[in] s 被搜索的字符串。
     * @param[in] c 要查找的字符（按 int 传入，只比较低 8 位）。
     * @return 找到时返回指向该字符的指针；未找到返回 NULL。
     * @note 实现见 Asm.asm。注意本实现也会匹配结尾的 '\0'，
     *       这是标准 C 的语义（`strchr(s, '\0')` 返回指向结尾 NUL 的指针）。
     */
    char* strchr(const char* s, int c);

    /* =========================================================================
     * 2. C++ 运行时兜底支持（由 CRT.cpp 提供）
     * =========================================================================
     * 裸机环境下没有 MSVC 的 CRT 启动代码（mainCRTStartup / _initterm），
     * 因此下列符号必须由我们兜底，否则只要源码里出现一个全局 C++ 对象，
     * 链接阶段就会报 LNK2001（无法解析的外部符号）。
     */

    /**
     * @brief 依次调用所有全局/静态 C++ 对象的构造函数。
     * @return 无。
     * @note **必须在内核或服务的入口函数中、使用任何全局 C++ 对象之前调用一次**。
     *       例如 XyOs 各模块在 DriverEntry / 模块入口里最先调用本函数。
     *       实现原理（MSVC）：在 `.CRT$XCA` 与 `.CRT$XCZ` 两个区段之间，
     *       链接器会按字母顺序自动排列所有 `.CRT$XCU`（构造函数指针表）条目，
     *       我们只需从锚点开始遍历到结束锚点，逐个调用即可。
     *       GCC/Clang 等 ELF 工具链则改为遍历链接器生成的 `.init_array` 区间。
     */
    void CallGlobalConstructors(void);

    /**
     * @brief 注册“退出时回调”——裸机环境下的空实现。
     * @param[in] func 需要注册的析构/清理函数指针（本实现直接忽略）。
     * @return 固定返回 0，表示“注册成功”。
     * @note 为什么要有它：只要翻译单元里存在带析构函数的全局/静态对象，
     *       MSVC 就会生成对 `atexit` 的调用。裸机内核永远不会“进程退出”，
     *       所以这里只需要让链接器找到符号并返回成功即可，不需要真正保存回调。
     *       代价是：全局对象的析构函数不会被执行（微内核/内核模块也不应该依赖它）。
     */
    int atexit(void (*func)(void));

    /**
     * @brief 纯虚函数调用（pure virtual call）兜底处理。
     * @return 固定返回 0。
     * @note 当 C++ 代码通过基类指针调用纯虚函数时（典型场景：对象尚未构造完成
     *       就被使用），MSVC 会生成对 `_purecall` 的调用。标准 CRT 的默认行为是
     *       弹错误对话框或直接 abort；裸机内核不能“弹框”，更不能递归崩溃，
     *       因此这里无条件返回，让调用方继续运行（由内核自己的断言/日志去发现
     *       这类逻辑错误）。返回 0 之后通常会继续执行到无效指令，
     *       所以建议在调试期配合断言使用。
     */
    int XYCRT_CDECL _purecall(void);

#ifdef __cplusplus
}
#endif

#endif /* _CRT_H_ */
