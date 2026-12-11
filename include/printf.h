///////////////////////////////////////////////////////////////////////////////
// \author (c) Marco Paland (info@paland.com)
//             2014-2019, PALANDesign Hannover, Germany
//
// \license The MIT License (MIT)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
//
// 原作者与许可证声明
// -----------------------------------------------------------------------------
// 上方英文段落为 MIT 许可证原文，具有法律效力，**必须原样保留、不得翻译或删改**，
// 这是 MIT 许可证的合规要求。下面是面向 XyOs 项目的中文说明。
//
// 本文件由 Marco Paland 的 tiny printf 演化而来（MIT 许可），XyOs 对其做了三件事：
//   1. 全部技术注释改写为中文 Doxygen 注释，方便内核开发者维护；
//   2. 保持“无 malloc、无文件系统、无线程、无系统调用”的嵌入式设计；
//   3. 与 XyCRT 的内存/字符串层（Asm.asm / MemPortable.c）配套使用，
//      使得整个格式化输出能力可以在 UEFI 内核态和纯裸机环境下工作。
///////////////////////////////////////////////////////////////////////////////

/**
 * @file    printf.h
 * @brief   面向裸机/嵌入式的“微型 printf”接口（XyCRT 格式化输出层）。
 *
 * @details
 * 标准库的 printf 依赖 malloc、locale、stdio 缓冲和操作系统文件描述符，
 * 这些在裸机内核里统统不存在。本实现是一个零分配（zero-allocation）、
 * 可重入、线程安全（不含任何全局状态）的替代品：
 *
 * - **输出出口只有一个**：`_putchar(char)`。你把它实现成“写串口”“写帧缓冲”
 *   “写调试端口”或“丢进环形缓冲区”，printf 就输出到哪里；
 * - **无动态内存**：所有数字/浮点转换都在栈上的定长缓冲区里完成
 *   （`PRINTF_NTOA_BUFFER_SIZE` / `PRINTF_FTOA_BUFFER_SIZE`，默认 32 字节）；
 * - **可裁剪**：通过宏可以关掉浮点（`PRINTF_DISABLE_SUPPORT_FLOAT`）、
 *   指数格式（`PRINTF_DISABLE_SUPPORT_EXPONENTIAL`）、long long 等，
 *   以缩小内核镜像体积；
 * - **命名隔离**：为了避免和标准库的 `printf` 冲突，这里用宏把 `printf`
 *   映射到内部符号 `printf_`，实际导出的符号始终带下划线后缀。
 *
 * @par 在 XyOs 中的典型用法
 * @code
 * // 1) 内核里实现唯一的输出出口（例如写 UEFI ConOut 或调试串口）
 * void _putchar(char c) { XySerialWrite(c); }
 *
 * // 2) 直接使用（宏会把 printf 展开为 printf_）
 * printf("XyCRT %s, boot at %p\n", XYCRT_VERSION_STRING, ImageBase);
 * @endcode
 *
 * @note 若同时链接了完整 libc（例如在 Windows 用户态做单元测试），
 *       请只包含本头文件并显式调用 `printf_`，避免宏替换带来的歧义。
 */


#ifndef _PRINTF_H_
#define _PRINTF_H_

#include <stdarg.h>
#include <stddef.h>


#ifdef __cplusplus
extern "C" {
#endif


/**
 * @brief 单个字符的输出出口（由使用方实现，本库只声明不定义）。
 *
 * @param[in] character 要输出的字符。
 * @return 无。
 *
 * @note 这是整个格式化输出层**唯一的硬件相关接口**，也是把 XyCRT 移植到新平台
 *       时必须实现的函数。XyCRT 自带一个空实现（CRT.cpp 中的 `_putchar`），
 *       它会把字符直接丢弃——保证库能独立链接、不会因为缺少符号而失败；
 *       真正要看到输出时，请在链接时用你自己的强符号覆盖它。
 * @warning 该函数会在一次 printf 调用中被高频调用（每个字符一次），
 *          如果直接做“一字符一次串口轮询”，在高波特率下会显著拖慢启动日志，
 *          建议在内部加一层小缓冲区。
 */
void _putchar(char character);


/**
 * @brief 微型 printf：把格式化结果逐字符送到 `_putchar`。
 *
 * @param[in] format 格式字符串，语法与标准 printf 基本一致
 *                   （支持 %d %i %u %x %X %o %b %c %s %a %p %r %% 以及 %f %e %g）。
 *                   `%a` 为 XyOS 扩展：8 位 ANSI/UTF-8 字符串（与 `%s` 同样按
 *                   `char*` 处理，但语义上专指窄字符串，见 `xyos_inline.h` 约定）；
 *                   `%r` 为 XyOS 扩展：UEFI `EFI_STATUS`，按指针宽度输出十六进制。
 * @return 实际“写出”的字符数（不含结尾的 '\0'）。
 *
 * @note 通过宏 `#define printf printf_` 把调用方代码里的 `printf` 重定向到本函数，
 *       从而避免与标准库符号同名导致的重复定义/覆盖问题。
 * @note 本函数内部只有一个 `char buffer[1]` 的哑缓冲区，真正的字符会立即
 *       通过 `_out_char` 回调进入 `_putchar`，因此是流式输出，不占额外内存。
 */
#define printf printf_
int printf_(const char* format, ...);


/**
 * @brief 微型 sprintf：把格式化结果写入调用方提供的缓冲区。
 *
 * @param[out] buffer 目标缓冲区，**必须足够大**，本函数不做任何边界检查。
 * @param[in]  format 格式字符串。
 * @return 写入缓冲区的字符数（不含结尾的 '\0'）。
 *
 * @warning 存在缓冲区溢出风险（与标准 sprintf 相同）。安全敏感场景请改用
 *          `snprintf_`；这也是为什么标准委员会后来推荐弃用 sprintf。
 * @note 宏 `#define sprintf sprintf_` 用于避免与标准库同名。
 */
#define sprintf sprintf_
int sprintf_(char* buffer, const char* format, ...);


/**
 * @brief 微型 snprintf：带长度限制的格式化输出（推荐使用的安全版本）。
 *
 * @param[out] buffer 目标缓冲区。
 * @param[in]  count  缓冲区可写入的最大字符数（**包含**结尾 '\0'）。
 * @param[in]  format 格式字符串。
 * @return “本应写入”的字符数（不含结尾 '\0'）。返回值 >= count 表示发生截断；
 *         只有返回值非负且小于 count，才说明字符串被完整写入。
 *
 * @note 返回值语义与 C99 标准 snprintf 完全一致，因此可以安全地用于
 *       “先算长度再分配”的两段式调用。
 */
#define snprintf  snprintf_
#define vsnprintf vsnprintf_
int  snprintf_(char* buffer, size_t count, const char* format, ...);


/**
 * @brief 微型 vsnprintf：接收 `va_list` 的版本，便于二次封装。
 *
 * @param[out] buffer 目标缓冲区。
 * @param[in]  count  缓冲区可写入的最大字符数（包含结尾 '\0'）。
 * @param[in]  format 格式字符串。
 * @param[in]  va     已经通过 `va_start` 初始化的可变参数列表。
 * @return 同 snprintf_()：返回本应写入的字符数，>= count 表示被截断。
 *
 * @note 典型用法是在自定义日志函数内部把可变参数原样透传下去：
 * @code
 * void KLog(const char* fmt, ...) {
 *     char buf[256]; va_list va; va_start(va, fmt);
 *     vsnprintf_(buf, sizeof(buf), fmt, va);
 *     va_end(va);
 *     // ... 再交给内核日志服务
 * }
 * @endcode
 */
int vsnprintf_(char* buffer, size_t count, const char* format, va_list va);


/**
 * @brief 微型 vprintf：接收 `va_list` 并输出到 `_putchar`。
 *
 * @param[in] format 格式字符串。
 * @param[in] va     已初始化的可变参数列表。
 * @return 写出的字符数（不含结尾 '\0'）。
 *
 * @note 用于在已经有 `va_list` 的上下文中（如自定义日志转发）直接输出。
 */
#define vprintf vprintf_
int vprintf_(const char* format, va_list va);


/**
 * @brief 带自定义输出回调的 printf：一次调用即可指定“写到哪里”。
 *
 * @param[in] out    输出回调：每产生一个字符调用一次，参数为字符与用户指针。
 * @param[in] arg    用户数据指针，会原样透传给 @p out。
 * @param[in] format 格式字符串。
 * @return 送往回调的字符数（不含结尾 '\0'）。
 *
 * @note 与 `_putchar` 的固定出口不同，本函数允许“同一次输出走不同目的地”，
 *       在微内核里非常实用，例如：把同一条日志同时写入串口和内存日志缓冲区，
 *       或者先格式化到调试通道再决定是否落盘。
 * @note 回调中的 buffer 参数被复用为 `out_fct_wrap_type` 结构体指针，
 *       这是实现层面的技巧，对调用方不可见。
 */
int fctprintf(void (*out)(char character, void* arg), void* arg, const char* format, ...);


#ifdef __cplusplus
}
#endif


#endif  // _PRINTF_H_
