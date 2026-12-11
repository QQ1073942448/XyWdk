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
// 本文件是 Marco Paland 的 tiny printf 的 XyCRT 分支版本：一个为“资源极度受限的
// 嵌入式/裸机环境”优化的 printf / sprintf / (v)snprintf 实现。
// 相比标准的 newlib/glibc printf，它不使用 malloc、不依赖 locale、不依赖 stdio
// 缓冲，所有状态都放在栈上，因此可重入、线程安全，并且可以在没有操作系统的内核态运行。
// （上方英文段落是 MIT 许可证原文，具有法律效力，必须原样保留，不得删除或翻译。）
//
///////////////////////////////////////////////////////////////////////////////

/**
 * @file    printf.c
 * @brief   微型 printf 引擎：把格式字符串 + 可变参数转换成字符流。
 *
 * @details
 * 整体架构是一个“两段式”设计，理解这两段就理解了全部代码：
 *
 * 1. **格式解析层 `_vsnprintf()`**：逐字符扫描格式串，解析出
 *    `%[标志][宽度][.精度][长度修饰]转换符` 五个部分，交给 `va_arg` 取出参数，
 *    再分派给具体的转换函数（十进制/十六进制/二进制/浮点/字符/字符串/指针）。
 * 2. **输出层 `out_fct_type`（函数指针）**：转换结果不会直接写死到某个设备，
 *    而是调用一个回调 `out(character, buffer, idx, maxlen)`。换一个回调，
 *    就换了一种输出目的地：
 *    - `_out_char`   —— 逐字符送给 `_putchar`（串口/调试口/帧缓冲）；
 *    - `_out_buffer` —— 写入内存缓冲区（sprintf/snprintf）；
 *    - `_out_null`   —— 只计数不写入（用于计算长度）；
 *    - `_out_fct`    —— 调用用户自定义回调（fctprintf）。
 *
 * 这套设计的直接好处：**一份格式化代码同时支撑 6 个公开 API**，而新增一种
 * 输出方式只需再写一个 3 行的回调，不需要改任何格式化逻辑。
 *
 * @par 为什么裸机内核需要自己的 printf
 * - 标准 printf 内部会调用 `malloc` 处理某些格式与 locale，裸机没有堆；
 * - 标准 printf 依赖 `FILE`/`FILE*` 与 stdio 缓冲，需要文件系统与锁；
 * - 标准 printf 体积巨大（glibc 的一个 printf 可能引来几十 KB），
 *   而本实现全开浮点也只有几 KB，可通过宏裁剪到 1KB 级别。
 *
 * @par 可裁剪的编译开关（在编译命令行 -D 或自定义 printf_config.h 中定义）
 * - `PRINTF_DISABLE_SUPPORT_FLOAT`      关闭 `%f`（省空间，不需要浮点则建议关闭）；
 * - `PRINTF_DISABLE_SUPPORT_EXPONENTIAL` 关闭 `%e/%g`；
 * - `PRINTF_DISABLE_SUPPORT_LONG_LONG`  关闭 `%ll` 与 64 位 `%p`；
 * - `PRINTF_DISABLE_SUPPORT_PTRDIFF_T`  关闭 `%t`；
 * - `PRINTF_NTOA_BUFFER_SIZE` / `PRINTF_FTOA_BUFFER_SIZE` 调整栈上转换缓冲区大小；
 * - `PRINTF_INCLUDE_CONFIG_H`           包含用户自己的 `printf_config.h`。
 *
 * @par XyOS 相对上游 tiny printf 的行为扩展
 * 上游对**未识别**的转换符走 `default:` 分支 —— 原样输出该字符，并且
 * **不消费对应的 varargs 参数**。因此 `%a` 会打印出字母 'a'，而且从这一处
 * 开始后面所有占位符都会读到错位的参数（表现为“整行日志全是 a”，
 * 后续 `%d`/`%u` 打印出栈上垃圾值）。XyOS 补齐了两个内核惯用、上游没有的
 * 转换符，二者的语义在 `XyWdk\include\xyos_inline.h` 中有文档约定：
 * - `%a`  —— **8 位 ANSI/UTF-8 字节流字符串**（内核日志与终端 I/O 的默认写法）。
 *   当前与 `%s` 行为一致，但保留为独立转换符：将来 `%s` 若改为 16 位宽字符
 *   （CHAR16，UEFI 遗留），已有 `%a` 调用点不受影响；
 * - `%r`  —— **UEFI `EFI_STATUS`**（`UINTN`，按指针宽度输出十六进制，
 *   形如 `0x800000000000000e`）。
 *
 * @note 所有缓冲区都是**栈上定长数组**，所以本文件是“零动态内存”的；
 *       这也意味着更长的数字/浮点输出会被截断而不是崩溃（安全的降级行为）。
 * @note 本文件不使用任何全局变量，因此天然可重入；多核同时打印只需在
 *       `_putchar` 里自己做串行化（加自旋锁），格式化本身无需加锁。
 * @copyright MIT License，原作者 Marco Paland（保留上游版权声明，见文件顶部）。
 */

#include <stdbool.h>
#include <stdint.h>

#include "printf.h"


// 若在全局范围内定义了这个宏（例如 gcc -DPRINTF_INCLUDE_CONFIG_H ...），
// 就会额外包含用户自己的 printf_config.h，用于在“不改本文件”的前提下定制配置。
// 默认：未定义（即使用本文件内的默认值）
#ifdef PRINTF_INCLUDE_CONFIG_H
#include "printf_config.h"
#endif


// 'ntoa'（整数转字符串）转换缓冲区大小。
// 必须在栈上放得下一个转换后（含补零）的数字，默认 32 字节：
// 二进制格式 64 位需要 64 个字符，若要用 %b 打印 64 位数请自行调大。
// 默认：32 字节
#ifndef PRINTF_NTOA_BUFFER_SIZE
#define PRINTF_NTOA_BUFFER_SIZE    32U
#endif

// 'ftoa'（浮点转字符串）转换缓冲区大小。
// 必须在栈上放得下一个转换后（含补零）的浮点数，默认 32 字节。
// 默认：32 字节
#ifndef PRINTF_FTOA_BUFFER_SIZE
#define PRINTF_FTOA_BUFFER_SIZE    32U
#endif

// 是否支持浮点类型（%f）。
// 注意：启用后编译器会引用 _fltused（见 CRT.cpp），这是 MSVC 下的浮点使用标记。
// 不需要打印浮点时建议关闭，可以显著减小内核镜像体积。
// 默认：启用
#ifndef PRINTF_DISABLE_SUPPORT_FLOAT
#define PRINTF_SUPPORT_FLOAT
#endif

// 是否支持指数形式的浮点表示（%e / %g）。
// 关闭后超过 PRINTF_MAX_FLOAT 的数会直接不输出（返回 0），而不是退化为指数形式。
// 默认：启用
#ifndef PRINTF_DISABLE_SUPPORT_EXPONENTIAL
#define PRINTF_SUPPORT_EXPONENTIAL
#endif

// 默认浮点精度（%f 未显式指定 .n 时的小数位数）。
// 默认：6 位
#ifndef PRINTF_DEFAULT_FLOAT_PRECISION
#define PRINTF_DEFAULT_FLOAT_PRECISION  6U
#endif

// 用 %f 能够直接输出的最大浮点绝对值。
// 超过这个范围时：若启用了指数支持则改用 %e 输出，否则不输出（返回 0）。
// 这个限制非常必要：标准 printf 会把 1e300 展开成 300 多个数字字符，
// 在栈缓冲区里必然溢出——这里宁可降级，不要溢出。
// 默认：1e9
#ifndef PRINTF_MAX_FLOAT
#define PRINTF_MAX_FLOAT  1e9
#endif

// 是否支持 long long 类型（%llu 以及 64 位指针 %p）。
// 默认：启用
#ifndef PRINTF_DISABLE_SUPPORT_LONG_LONG
#define PRINTF_SUPPORT_LONG_LONG
#endif

// 是否支持 ptrdiff_t 类型（%t）。
// ptrdiff_t 通常被定义为 long 或 long long，因此这里要根据它的大小
// 自动映射到 FLAGS_LONG 或 FLAGS_LONG_LONG。
// 默认：启用
#ifndef PRINTF_DISABLE_SUPPORT_PTRDIFF_T
#define PRINTF_SUPPORT_PTRDIFF_T
#endif

///////////////////////////////////////////////////////////////////////////////

// 内部标志位定义：用位掩码携带“解析出来的格式修饰信息”。
// 之所以用位标志而不是结构体，是为了让整个解析状态只占一个 32 位寄存器，
// 在资源受限的嵌入式平台上更省栈空间、传递更快。
// 每一位的含义与 printf 格式串中的修饰符一一对应，见下面注释。
#define FLAGS_ZEROPAD   (1U <<  0U)  // 用 '0' 而不是空格在左侧补位（%05d）
#define FLAGS_LEFT      (1U <<  1U)  // 左对齐（%-5d），空格补在右侧
#define FLAGS_PLUS      (1U <<  2U)  // 总是显示符号（%+d），正数也带 '+'
#define FLAGS_SPACE     (1U <<  3U)  // 正数前补一个空格（% d）
#define FLAGS_HASH      (1U <<  4U)  // 显示前缀（%#x -> 0x, %#b -> 0b）
#define FLAGS_UPPERCASE (1U <<  5U)  // 大写输出（%X/%E/%G 以及 0X 前缀）
#define FLAGS_CHAR      (1U <<  6U)  // 长度修饰 hh：参数先截断为 char
#define FLAGS_SHORT     (1U <<  7U)  // 长度修饰 h ：参数先截断为 short
#define FLAGS_LONG      (1U <<  8U)  // 长度修饰 l ：参数为 long
#define FLAGS_LONG_LONG (1U <<  9U)  // 长度修饰 ll：参数为 long long
#define FLAGS_PRECISION (1U << 10U)  // 格式串中确实给出了精度 .n（用于区分 ".0" 与未指定）
#define FLAGS_ADAPT_EXP (1U << 11U)  // %g 模式：根据数值大小在 %f 与 %e 之间自动切换


// 引入 float.h 以使用 DBL_MAX（只在启用浮点时才需要；
// 本库只用它判断“是否为无穷大”，不依赖 float.h 里的任何函数）。
#if defined(PRINTF_SUPPORT_FLOAT)
#include <float.h>
#endif


// 输出回调函数类型：格式化引擎通过它把“一个字符”送到目的地。
// 参数：
//   character —— 要输出的字符；传入 0（'\0'）表示“结束，请写入字符串结尾符”
//   buffer    —— 目的地上下文（内存缓冲区指针 / 自定义结构体指针等）
//   idx       —— 当前已输出的字符序号（从 0 开始）
//   maxlen    —— 缓冲区容量上限（写内存时用于防越界；-1 表示无限制）
// 注意：回调内部必须自己检查 idx < maxlen，这是本库“不越界”的唯一保障点。
typedef void (*out_fct_type)(char character, void* buffer, size_t idx, size_t maxlen);


// 包装结构体：把“用户回调 + 用户数据”打包成一个整体，
// 从而可以把它的地址当成 buffer 参数穿递进 _vsnprintf
// （这是不用全局变量就能传递用户上下文的技巧）。
typedef struct {
  void  (*fct)(char character, void* arg);
  void* arg;
} out_fct_wrap_type;


// 输出到内存缓冲区（sprintf / snprintf 使用）。
// 核心就一个保护：只有 idx 还在 [0, maxlen) 范围内才写入，
// 保证 snprintf 永远不会写穿调用方给的缓冲区；
// 超出范围时字符被静默丢弃，但 idx 依然递增，
// 这样 _vsnprintf 最终仍能返回“本应写入的长度”（C99 语义）。
static inline void _out_buffer(char character, void* buffer, size_t idx, size_t maxlen)
{
  if (idx < maxlen) {
    ((char*)buffer)[idx] = character;
  }
}


// 空输出：什么也不做，只让计数继续跑。
// 用于“只要长度、不要输出”的场景（例如预先计算 buffer 大小），
// 以及 buffer == NULL 时的安全降级（见 _vsnprintf 开头）。
static inline void _out_null(char character, void* buffer, size_t idx, size_t maxlen)
{
  (void)character; (void)buffer; (void)idx; (void)maxlen;
}


// 输出到 _putchar（printf / vprintf 使用）。
// 这里过滤了 character == 0：因为格式化结束时 _vsnprintf 会发一个 0 表示
// “写入字符串结尾符”，而串口/调试口不需要这个 0，否则会在终端上多出乱码。
static inline void _out_char(char character, void* buffer, size_t idx, size_t maxlen)
{
  (void)buffer; (void)idx; (void)maxlen;
  if (character) {
    _putchar(character);
  }
}


// 输出到用户自定义回调（fctprintf 使用）。
// 此时 buffer 实际指向 out_fct_wrap_type 结构体，需要先转回结构体指针，
// 再用里面保存的 fct/arg 完成真正的输出——这就是“把函数指针当数据传”的用法。
// 同样过滤 character == 0，理由同上。
static inline void _out_fct(char character, void* buffer, size_t idx, size_t maxlen)
{
  (void)idx; (void)maxlen;
  if (character) {
    // 此时 buffer 实际指向 out_fct_wrap_type 结构体，转回结构体指针后取出用户回调
    ((out_fct_wrap_type*)buffer)->fct(character, ((out_fct_wrap_type*)buffer)->arg);
  }
}


// 内部使用的“安全 strlen”：最多只看 maxsize 个字符。
// 为什么不用 strnlen/strlen：裸机环境没有 libc；而且 %s 的精度（.n）语义
// 要求“先知道长度才能算补位空格”，又不能因为参数未终止而跑飞。
// \return 字符串长度（不含结尾 0），且不超过 maxsize
static inline unsigned int _strnlen_s(const char* str, size_t maxsize)
{
  const char* s;
  for (s = str; *s && maxsize--; ++s);
  return (unsigned int)(s - str);
}


// 内部函数：判断字符是否为十进制数字 '0'..'9'。
// 用于解析格式串中的宽度与精度，不依赖 isdigit（后者会引用 locale 与 libc）。
// \return 是数字返回 true
static inline bool _is_digit(char ch)
{
  return (ch >= '0') && (ch <= '9');
}


// 内部函数：解析格式串中的十进制数字串为 unsigned int（宽度/精度用）。
// 采用“边解析边推进指针”的写法：**str 是二级指针，会随解析前进，
// 这样调用方无需自己计算“消耗了几个字符”，直接接着解析下一个字段即可。
static unsigned int _atoi(const char** str)
{
  unsigned int i = 0U;
  while (_is_digit(**str)) {
    i = i * 10U + (unsigned int)(*((*str)++) - '0');
  }
  return i;
}


// 内部函数：把“倒序存放的数字字符”按正确顺序输出，并处理宽度补位。
//
// 为什么数字是倒序存的：整数转字符串时，用 value % base 得到的是最低位，
// 而最低位应该写在最后，所以最自然的写法就是“低位先写进 buf，最后反着输出”，
// 这样完全不需要任何内存搬移（比“先写正序再 memmove”快）。
//
// 补位规则（与 C 标准 printf 一致）：
// 1. 右对齐且非 '0' 补位：先补空格，再输出倒序字符；
// 2. 左对齐 '%-'：先输出字符，再补空格到 width；
// 3. '0' 补位不在这里做 —— 它是“数字的引导零”，
//    必须插在符号/前缀之后，因此在 _ntoa_format 里就预先塞进 buf 了。
static size_t _out_rev(out_fct_type out, char* buffer, size_t idx, size_t maxlen, const char* buf, size_t len, unsigned int width, unsigned int flags)
{
  const size_t start_idx = idx;

  // 前导空格补位：只在“右对齐且非 '0' 补位”时发生
  // （'0' 补位已由 _ntoa_format 插入到数字前面，不能再补空格）
  if (!(flags & FLAGS_LEFT) && !(flags & FLAGS_ZEROPAD)) {
    for (size_t i = len; i < width; i++) {
      out(' ', buffer, idx++, maxlen);
    }
  }

  // 倒序输出实际内容：--len 从末尾（最高位）开始，一个字符一个字符送回
  while (len) {
    out(buf[--len], buffer, idx++, maxlen);
  }

  // 尾部空格补位：左对齐（%-）时，内容写完后把宽度补齐到 width
  if (flags & FLAGS_LEFT) {
    while (idx - start_idx < width) {
      out(' ', buffer, idx++, maxlen);
    }
  }

  return idx;
}


// 内部函数：对“已经倒序存好的数字字符”做最终修饰（补零 / 加前缀 / 加符号）。
// 顺序非常讲究，必须严格按 C 标准来的：
//   [空格补位] [符号 + / - / 空格] [0x / 0X / 0b 前缀] [引导零] [数字本体]
// 这就是为什么补零、前缀、符号都在这里一次性塞进 buf，
// 而 _out_rev 只负责倒着把它们吐出来。
static size_t _ntoa_format(out_fct_type out, char* buffer, size_t idx, size_t maxlen, char* buf, size_t len, bool negative, unsigned int base, unsigned int prec, unsigned int width, unsigned int flags)
{
  // 补前导零。分两层：
  // 1) 精度 prec 要求的零（%0.5d 必须至少 5 位数字）：无论是否要求宽度都要补；
  // 2) '0' 标志要求的零（%05d 补到宽度 5）：仅在未指定精度时生效。
  // 注意：如果后面还要加符号或空格，先把 width-- ，
  //       因为符号/空格本身要占一个字符位，否则 %+05d 会多输出一位。
  if (!(flags & FLAGS_LEFT)) {
    if (width && (flags & FLAGS_ZEROPAD) && (negative || (flags & (FLAGS_PLUS | FLAGS_SPACE)))) {
      width--;
    }
    while ((len < prec) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = '0';
    }
    while ((flags & FLAGS_ZEROPAD) && (len < width) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = '0';
    }
  }

  // 处理 '#' 标志：插入进制前缀（0x / 0X / 0b）。
  // 注意 buf 是倒序的，所以“前缀字母（x/b）”先写、“0” 后写，
  // 倒序输出后就得到正确的 “0x” 顺序。
  // 第一个 if 处理一个坑：当 len 刚好等于 prec/width 时，
  // 必须把末尾的 '0' 挤掉再插前缀，否则会超过宽度限制。
  if (flags & FLAGS_HASH) {
    if (!(flags & FLAGS_PRECISION) && len && ((len == prec) || (len == width))) {
      len--;
      if (len && (base == 16U)) {
        len--;
      }
    }
    if ((base == 16U) && !(flags & FLAGS_UPPERCASE) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = 'x';
    }
    else if ((base == 16U) && (flags & FLAGS_UPPERCASE) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = 'X';
    }
    else if ((base == 2U) && (len < PRINTF_NTOA_BUFFER_SIZE)) {
      buf[len++] = 'b';
    }
    if (len < PRINTF_NTOA_BUFFER_SIZE) {
      buf[len++] = '0';
    }
  }

  // 最后处理符号位。优先级：负号 > '+' 标志 > ' ' 标志，
  // 因为 '+ ' 与 ' ' 同时存在时，标准要求 '+' 优先、空格忽略。
  if (len < PRINTF_NTOA_BUFFER_SIZE) {
    if (negative) {
      buf[len++] = '-';
    }
    else if (flags & FLAGS_PLUS) {
      buf[len++] = '+';  // 已有 '+' 时忽略空格标志
    }
    else if (flags & FLAGS_SPACE) {
      buf[len++] = ' ';
    }
  }

  return _out_rev(out, buffer, idx, maxlen, buf, len, width, flags);
}


// 内部函数：long 类型的整数转字符串（十进制/十六进制/八进制/二进制通用）。
//
// 设计要点：
// - **统一用“无符号”参数接收**：负数由调用方传“绝对值 + negative 标志”进来，
//   这样只实现一套无符号转换即可，避开了“-LONG_MIN 溢出”的经典陷阱；
// - **buf 在栈上**（PRINTF_NTOA_BUFFER_SIZE 字节），整个库因此无需 malloc；
// - '#' 对 0 值无意义（标准要求 %#x 打印 0 时不带 0x），所以先把标志清掉。

static size_t _ntoa_long(out_fct_type out, char* buffer, size_t idx, size_t maxlen, unsigned long value, bool negative, unsigned long base, unsigned int prec, unsigned int width, unsigned int flags)
{
  char buf[PRINTF_NTOA_BUFFER_SIZE];
  size_t len = 0U;

  // 值为 0 时不输出进制前缀（%#x 打印 0 应为 "0" 而非 "0x0"）
  // 清零前缀标志
  // 仅当没指定精度、或值非 0 时才真正写入数字（%.0d 打印 0 应输出空串）
  if (!(flags & FLAGS_PRECISION) || value) {
    do {
      const char digit = (char)(value % base);
      buf[len++] = digit < 10 ? '0' + digit : (flags & FLAGS_UPPERCASE ? 'A' : 'a') + digit - 10;
      value /= base;
    } while (value && (len < PRINTF_NTOA_BUFFER_SIZE));
  }

  return _ntoa_format(out, buffer, idx, maxlen, buf, len, negative, (unsigned int)base, prec, width, flags);
}


// 内部函数：long long（64 位）版本的整数转字符串。
// 与 _ntoa_long 逻辑完全一致，只是宽度从 32 位变为 64 位。
// 之所以必须单独写一份（而不是用模板/宏）：C 语言没有模板，
// 而递归调用 _ntoa_long 会造成截断错误；宏展开又会让调试信息混乱。
// 代码重复但一目了然，这也是 tiny printf 坚持的风格。

#if defined(PRINTF_SUPPORT_LONG_LONG)
static size_t _ntoa_long_long(out_fct_type out, char* buffer, size_t idx, size_t maxlen, unsigned long long value, bool negative, unsigned long long base, unsigned int prec, unsigned int width, unsigned int flags)
{
  char buf[PRINTF_NTOA_BUFFER_SIZE];
  size_t len = 0U;

  // 值为 0 时不输出进制前缀（同 _ntoa_long）
  if (!value) {
    flags &= ~FLAGS_HASH;
  }

  // 仅在“未指定精度”或“值非 0”时写入数字（%.0d 打印 0 应输出空串）
  if (!(flags & FLAGS_PRECISION) || value) {
    do {
      const char digit = (char)(value % base);
      buf[len++] = digit < 10 ? '0' + digit : (flags & FLAGS_UPPERCASE ? 'A' : 'a') + digit - 10;
      value /= base;
    } while (value && (len < PRINTF_NTOA_BUFFER_SIZE));
  }

  return _ntoa_format(out, buffer, idx, maxlen, buf, len, negative, (unsigned int)base, prec, width, flags);
}
#endif  // PRINTF_SUPPORT_LONG_LONG


#if defined(PRINTF_SUPPORT_FLOAT)

#if defined(PRINTF_SUPPORT_EXPONENTIAL)
// 前置声明：_ftoa 在遇到超过 PRINTF_MAX_FLOAT 的超大值时要转向 _etoa 的指数格式，
// 而 _etoa 内部又会回调 _ftoa 输出尾数，二者互相引用，必须先声明。
static size_t _etoa(out_fct_type out, char* buffer, size_t idx, size_t maxlen, double value, unsigned int prec, unsigned int width, unsigned int flags);
#endif


// 内部函数：定点十进制浮点转字符串（对应 %f / %F）。
//
// 整体思路（全部在栈上完成，不用任何浮点库）：
//   1. 先处理 NaN / ±Inf 三个特例（它们无法用整数运算表达）；
//   2. 范围检查：超过 PRINTF_MAX_FLOAT 则降级为指数格式（否则会打印出上百位数字）
//   3. 拆符号：value 转为绝对值，符号位最后才补
//   4. 拆整数/小数：whole = (int)value，小数部分乘 10^prec 后取整得到 frac
//   5. **舍入**：按“四舍六入五取偶”（银行家舍入）处理，与 C 标准一致
//   6. 先写小数（倒序）、再写整数（倒序）、最后加符号，交给 _out_rev 倒序输出
//
// 为什么要做舍入而不是直接截断：直接截断会让 0.999 打印成 0.99（误差累积），
// 而 printf 的契约是“四舍五入到指定精度”。
//
// @note 本实现是“简易版” dtoa：对绝大多数内核日志场景（温度、电压、百分比）
//       精度完全够用；但它不做二进制到十进制的完美转换（那需要 Dragon4/Grisu）。
static size_t _ftoa(out_fct_type out, char* buffer, size_t idx, size_t maxlen, double value, unsigned int prec, unsigned int width, unsigned int flags)
{
  char buf[PRINTF_FTOA_BUFFER_SIZE];
  size_t len  = 0U;
  double diff = 0.0;

  // 10 的幂次查表。为什么用查表而不是 pow()：
  // pow() 属于 libm，裸机没接 libm；而且整数幂用查表零开销。
  // 表上限到 1e9 与下面的“精度最多 9 位”限制相配合。
  static const double pow10[] = { 1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000 };

  // 先处理 IEEE754 特例：
  // value != value 是判断 NaN 的经典手法（NaN 与自身不相等），
  // 不依赖 <math.h> 的 isnan()。
  // 注意 "fni-" / "fni" 是倒序写入的 "-inf" / "inf"，
  // 因为 _out_rev 会把它反着输出。
  if (value != value)
    return _out_rev(out, buffer, idx, maxlen, "nan", 3, width, flags);
  if (value < -DBL_MAX)
    return _out_rev(out, buffer, idx, maxlen, "fni-", 4, width, flags);
  if (value > DBL_MAX)
    return _out_rev(out, buffer, idx, maxlen, (flags & FLAGS_PLUS) ? "fni+" : "fni", (flags & FLAGS_PLUS) ? 4U : 3U, width, flags);

  // 超大值处理：标准 printf 会把整数部分“每一位都打印出来”，
  // 1e300 就是 301 个数字字符 —— 在 32 字节的栈缓冲区里必然溢出 = 内核崩溃。
  // 因此这里宁可降级：启用指数支持时用 %e 输出，否则直接不输出（返回 0）。
  // 这体现了嵌入式库的核心原则：宁可功能降级，也不能溢出。
  if ((value > PRINTF_MAX_FLOAT) || (value < -PRINTF_MAX_FLOAT)) {
#if defined(PRINTF_SUPPORT_EXPONENTIAL)
    return _etoa(out, buffer, idx, maxlen, value, prec, width, flags);
#else
    return 0U;
#endif
  }

  // 判符号：先转为绝对值，后续全程用正数运算，最后再补 '-'。
  bool negative = false;
  if (value < 0) {
    negative = true;
    value = 0 - value;
  }

  // 未显式给出 .n 时使用默认精度（PRINTF_DEFAULT_FLOAT_PRECISION，默认 6 位）
  if (!(flags & FLAGS_PRECISION)) {
    prec = PRINTF_DEFAULT_FLOAT_PRECISION;
  }
  // 精度上限 9：因为 pow10[] 最大到 1e9，prec >= 10 会越表（并导致整数溢出）。
  // 超出部分用 '0' 字符占位（它们是倒序 buf 的开头，倒序输出后位于末尾）。
  while ((len < PRINTF_FTOA_BUFFER_SIZE) && (prec > 9U)) {
    buf[len++] = '0';
    prec--;
  }

  int whole = (int)value;
  double tmp = (value - whole) * pow10[prec];
  unsigned long frac = (unsigned long)tmp;
  diff = tmp - frac;

  if (diff > 0.5) {
    ++frac;
    // 进位处理：小数部分四舍五入后可能满十，如 0.99（prec=1）
    // 应当变成 1.0，所以 frac 归零并把整数部分加 1。
    if (frac >= pow10[prec]) {
      frac = 0;
      ++whole;
    }
  }
  else if (diff < 0.5) {
  }
  else if ((frac == 0U) || (frac & 1U)) {
    // 恰好 0.5 时向“偶数”方向舍入（银行家舍入），
    // 这样做可以避免大量统计数据平均后的系统性偏差。
    ++frac;
  }

  if (prec == 0U) {
    diff = value - (double)whole;
    if ((!(diff < 0.5) || (diff > 0.5)) && (whole & 1)) {
      // prec == 0 时的特殊舍入：正好 .5 且整数部分为奇数才进位
      // 例：1.5 -> 2，但 2.5 -> 2（保偶数）
      ++whole;
    }
  }
  else {
    unsigned int count = prec;
    // 先倒序写入小数部分：连续 % 10 / / 10 逐位取出，'0' 用 48 偏移（ASCII）
    while (len < PRINTF_FTOA_BUFFER_SIZE) {
      --count;
      buf[len++] = (char)(48U + (frac % 10U));
      if (!(frac /= 10U)) {
        break;
      }
    }
    // 高位（未取完的位）补 '0'，例如 0.001 打印为 0.001000
    while ((len < PRINTF_FTOA_BUFFER_SIZE) && (count-- > 0U)) {
      buf[len++] = '0';
    }
    if (len < PRINTF_FTOA_BUFFER_SIZE) {
      // 小数点：因为 buf 是倒序的，小数点在“小数位之后、整数位之前”写入
      buf[len++] = '.';
    }
  }

  // 再倒序写入整数部分（紧接在小数点之后，倒序输出时自然在左侧）
  while (len < PRINTF_FTOA_BUFFER_SIZE) {
    buf[len++] = (char)(48 + (whole % 10));
    if (!(whole /= 10)) {
      break;
    }
  }

  // '0' 补位：同样要注意先给符号/空格让出一个字符位（width--）
  if (!(flags & FLAGS_LEFT) && (flags & FLAGS_ZEROPAD)) {
    if (width && (negative || (flags & (FLAGS_PLUS | FLAGS_SPACE)))) {
      width--;
    }
    while ((len < width) && (len < PRINTF_FTOA_BUFFER_SIZE)) {
      buf[len++] = '0';
    }
  }

  // 最后补符号位（与整数转换完全一致的优先级：负号 > '+' > ' '）
  if (len < PRINTF_FTOA_BUFFER_SIZE) {
    if (negative) {
      buf[len++] = '-';
    }
    else if (flags & FLAGS_PLUS) {
      buf[len++] = '+';  // 已有 '+' 时忽略空格标志
    }
    else if (flags & FLAGS_SPACE) {
      buf[len++] = ' ';
    }
  }

  return _out_rev(out, buffer, idx, maxlen, buf, len, width, flags);
}


#if defined(PRINTF_SUPPORT_EXPONENTIAL)
// 内部函数：指数形式的浮点输出（%e / %E / %g / %G）。
// 本函数由 Martijn Jasperse <m.jasperse@gmail.com> 贡献（MIT 许可）。
//
// 它只做两件事：
//   1. 把 value 拆成 “尾数 × 10^expval” 的形式（用位运算 + 多项式逼近快速估算指数）；
//   2. 尾数交给 _ftoa 按普通浮点输出，自己再补上 "e+XX" / "E+XX" 后缀。
//
// 为什么不用 libm 的 log10/frexp：裸机没接 libm；而 IEEE754 的位布局本身就是
// “符号 + 指数 + 尾数”，直接拆位比调用库函数更快且零依赖。
static size_t _etoa(out_fct_type out, char* buffer, size_t idx, size_t maxlen, double value, unsigned int prec, unsigned int width, unsigned int flags)
{
  // 先处理 NaN / ±Inf：指数格式无法表达它们，直接转交 _ftoa 输出 "nan"/"inf"
  if ((value != value) || (value > DBL_MAX) || (value < -DBL_MAX)) {
    return _ftoa(out, buffer, idx, maxlen, value, prec, width, flags);
  }

  // 先取出符号，后续一律用绝对值运算，指数部分单独记录正负
  const bool negative = value < 0;
  if (negative) {
    value = -value;
  }

  // 未显式指定精度时使用默认精度
  if (!(flags & FLAGS_PRECISION)) {
    prec = PRINTF_DEFAULT_FLOAT_PRECISION;
  }

  // 确定十进制指数 expval。
  // 算法思路源自 David Gay 的 dtoa 实现（https://www.ampl.com/netlib/fp/dtoa.c）：
  // 先取出 IEEE754 的二进制指数得到 log2，再用常数乘法换算成 log10 初值，
  // 最后用一个线性修正项（在 1.5 附近展开 ln）提高精度。
  // 这一步只需要几次乘加，比调用 log10() 快得多。
  union {
    uint64_t U;
    double   F;
  } conv;

  conv.F = value;
  int exp2 = (int)((conv.U >> 52U) & 0x07FFU) - 1023;           // 相当于 log2(value)：右移 52 位取指数域，减去偏置 1023
  conv.U = (conv.U & ((1ULL << 52U) - 1U)) | (1023ULL << 52U);  // 把指数域强制置为 1023，使 conv.F 落在 [1,2) 区间，便于多项式逼近
  // 由 log2 整数部分 + log10 展开项估算出十进制指数 expval
  int expval = (int)(0.1760912590558 + exp2 * 0.301029995663981 + (conv.F - 1.5) * 0.289529654602168);
  // 接下来要算出 10^expval，但必须保证不溢出：
  // 把 10^expval 拆成 2^n × e^z（z 是一个很小的数），
  // 2^n 部分直接构造 IEEE754 指数域，e^z 部分用多项式算，安全性最高。
  exp2 = (int)(expval * 3.321928094887362 + 0.5);
  const double z  = expval * 2.302585092994046 - exp2 * 0.6931471805599453;
  const double z2 = z * z;
  conv.U = (uint64_t)(exp2 + 1023) << 52U;
  // 用连分式展开计算 e^z（比泰勒级数收敛更快，且只需 3 次除法）；
  // 参见 https://en.wikipedia.org/wiki/Exponential_function#Continued_fractions_for_ex
  conv.F *= 1 + 2 * z / (2 - z + (z2 / (6 + (z2 / (10 + z2 / 14)))));
  // 修正舍入误差：如果估算出的 conv.F 超过原值，说明指数估高了，退一位并除以 10
  if (value < conv.F) {
    expval--;
    conv.F /= 10;
  }

  // 指数部分固定按 "%+03d" 格式输出（如 e+05、e-12），最大 307，
  // 因此需要预留 4～5 个字符位（3 位数字 + 符号 + 可选的第五位）
  unsigned int minwidth = ((expval < 100) && (expval > -100)) ? 4U : 5U;

  // 在 %g 模式下，prec 表示“有效数字个数”而不是小数位数
  if (flags & FLAGS_ADAPT_EXP) {
    // 判断是否需要回退为 %f 模式：C 标准规定 %g 在 value 属于 [1e-4, 1e6)
    // 区间时使用定点表示（看起来更像人的直觉，不用科学计数法）
    if ((value >= 1e-4) && (value < 1e6)) {
      if ((int)prec > expval) {
        prec = (unsigned)((int)prec - expval - 1);
      }
      else {
        prec = 0;
      }
      flags |= FLAGS_PRECISION;   // make sure _ftoa respects precision
      // 回退为定点表示：指数部分不需要字符，置零即可跳过后缀输出
      minwidth = 0U;
      expval   = 0;
    }
    else {
      // 指数形式下，整数部分只占 1 位有效数字，所以精度减 1
      if ((prec > 0) && (flags & FLAGS_PRECISION)) {
        --prec;
      }
    }
  }

  // 计算尾数部分可用的宽度：总宽度减去指数后缀占用的字符数
  unsigned int fwidth = width;
  if (width > minwidth) {
    // 未回退：扣掉指数部分需要的字符数，剩下的给尾数
    fwidth -= minwidth;
  } else {
    // 宽度不够分，回退为默认的“不补位”方式，避免算出负数宽度
    fwidth = 0U;
  }
  if ((flags & FLAGS_LEFT) && minwidth) {
    // 左对齐且需要补指数后缀时，尾数部分不再补空格
    // （否则空格会被夹在数字和指数之间，格式就不对了）
    fwidth = 0U;
  }

  // 归一化：把 value 除以 conv.F（≈ 10^expval），得到 [1,10) 区间的尾数
  if (expval) {
    value /= conv.F;
  }

  // 输出尾数部分：交给 _ftoa，并且必须清掉 FLAGS_ADAPT_EXP，
  // 否则 _ftoa 会误以为还在 %g 模式而重复处理
  const size_t start_idx = idx;
  idx = _ftoa(out, buffer, idx, maxlen, negative ? -value : value, prec, fwidth, flags & ~FLAGS_ADAPT_EXP);

  // 输出指数部分（minwidth == 0 表示回退成了 %f 模式，不需要后缀）
  if (minwidth) {
    // 输出指数符号字符：小写 'e' 或大写 'E'
    out((flags & FLAGS_UPPERCASE) ? 'E' : 'e', buffer, idx++, maxlen);
    // 输出指数数值：复用整数转换，强制 '0' 补位 + 总是带符号（如 e+05、e-12）
    idx = _ntoa_long(out, buffer, idx, maxlen, (expval < 0) ? -expval : expval, expval < 0, 10, 0, minwidth-1, FLAGS_ZEROPAD | FLAGS_PLUS);
    // 左对齐时需要把整体宽度补齐到 width（补在指数后缀之后）
    if (flags & FLAGS_LEFT) {
      while (idx - start_idx < width) out(' ', buffer, idx++, maxlen);
    }
  }
  return idx;
}
#endif  // PRINTF_SUPPORT_EXPONENTIAL
#endif  // PRINTF_SUPPORT_FLOAT


// =============================================================================
// 核心：格式化引擎 _vsnprintf
// =============================================================================
// 它把“格式串 + 可变参数”变成一个字符流，通过 out 回调逐个字符推送。
// 格式串语法：%[标志][宽度][.精度][长度修饰]转换符
// 整个过程就是一次单遍扫描：遇到普通字符就直接输出，
// 遇到 '%' 就依次解析五个字段，然后分派到具体转换函数。
// 所有公开 API（printf/sprintf/snprintf/...）都只是“选一个 out 回调 + 调它”。
static int _vsnprintf(out_fct_type out, char* buffer, const size_t maxlen, const char* format, va_list va)
{
  unsigned int flags, width, precision, n;
  size_t idx = 0U;

  if (!buffer) {
    // buffer 为空时降级为“只计数不输出”，这让 snprintf(NULL, 0, ...) 算长度成为可能
    out = _out_null;
  }

  while (*format)
  {
    // 是否是格式声明？格式：%[标志][宽度][.精度][长度修饰]转换符
    if (*format != '%') {
      // 不是：普通字符，原样输出（这就是 %s 文本的快速路径）
      out(*format, buffer, idx++, maxlen);
      format++;
      continue;
    }
    else {
      // 是：跳过 '%'，开始逐字段解析
      format++;
    }

    // 解析标志位：用 do-while(n) 循环支持多个标志连续出现，如 "%-08d"
    flags = 0U;
    do {
      switch (*format) {
        case '0': flags |= FLAGS_ZEROPAD; format++; n = 1U; break;
        case '-': flags |= FLAGS_LEFT;    format++; n = 1U; break;
        case '+': flags |= FLAGS_PLUS;    format++; n = 1U; break;
        case ' ': flags |= FLAGS_SPACE;   format++; n = 1U; break;
        case '#': flags |= FLAGS_HASH;    format++; n = 1U; break;
        default :                                   n = 0U; break;
      }
    } while (n);

    // 解析宽度字段：可以是数字字面量，也可以是 '*'（从参数里取，支持 "%*d"）
    width = 0U;
    if (_is_digit(*format)) {
      width = _atoi(&format);
    }
    else if (*format == '*') {
      const int w = va_arg(va, int);
      if (w < 0) {
        flags |= FLAGS_LEFT;    // 宽度为负 = 左对齐（"%*d" 传负数的情形）
        width = (unsigned int)-w;
      }
      else {
        width = (unsigned int)w;
      }
      format++;
    }

    // 解析精度字段：'.' 后才算“显式给出精度”（FLAGS_PRECISION 用于区分 ".0" 与未指定）
    precision = 0U;
    if (*format == '.') {
      flags |= FLAGS_PRECISION;
      format++;
      if (_is_digit(*format)) {
        precision = _atoi(&format);
      }
      else if (*format == '*') {
        const int prec = (int)va_arg(va, int);
        precision = prec > 0 ? (unsigned int)prec : 0U;
        format++;
      }
    }

    // 解析长度修饰符：l/ll/h/hh/t/j/z，决定从 va_arg 取多大的整数。
    // t/j/z 的大小依赖平台（x64 下通常都是 64 位），
    // 所以在编译期用 sizeof 判断该归为 LONG 还是 LONG_LONG——这是跨平台的关锤。
    switch (*format) {
      case 'l' :
        flags |= FLAGS_LONG;
        format++;
        if (*format == 'l') {
          flags |= FLAGS_LONG_LONG;
          format++;
        }
        break;
      case 'h' :
        flags |= FLAGS_SHORT;
        format++;
        if (*format == 'h') {
          flags |= FLAGS_CHAR;
          format++;
        }
        break;
#if defined(PRINTF_SUPPORT_PTRDIFF_T)
      case 't' :
        flags |= (sizeof(ptrdiff_t) == sizeof(long) ? FLAGS_LONG : FLAGS_LONG_LONG);
        format++;
        break;
#endif
      case 'j' :
        flags |= (sizeof(intmax_t) == sizeof(long) ? FLAGS_LONG : FLAGS_LONG_LONG);
        format++;
        break;
      case 'z' :
        flags |= (sizeof(size_t) == sizeof(long) ? FLAGS_LONG : FLAGS_LONG_LONG);
        format++;
        break;
      default :
        break;
    }

    // 解析转换符并分派到对应的转换函数
    switch (*format) {
      case 'd' :
      case 'i' :
      case 'u' :
      case 'x' :
      case 'X' :
      case 'o' :
      case 'b' : {
        // 根据转换符确定进制：x/X=16，o=8，b=2，其余（d/i/u）=10
        unsigned int base;
        if (*format == 'x' || *format == 'X') {
          base = 16U;
        }
        else if (*format == 'o') {
          base =  8U;
        }
        else if (*format == 'b') {
          base =  2U;
        }
        else {
          base = 10U;
          flags &= ~FLAGS_HASH;   // 十进制不支持 '#' 前缀（%#d 无意义）
        }
        // 大写输出：%X 的字母与 0X 前缀都要大写
        if (*format == 'X') {
          flags |= FLAGS_UPPERCASE;
        }

        // u/x/X/o/b 是无符号格式，不应带 '+'/' ' 标志（标准行为）
        if ((*format != 'i') && (*format != 'd')) {
          flags &= ~(FLAGS_PLUS | FLAGS_SPACE);
        }

        // 一旦指定了精度，'0' 补位标志就失效（C 标准规定：%.5d 与 %05d 不能叠加）
        if (flags & FLAGS_PRECISION) {
          flags &= ~FLAGS_ZEROPAD;
        }

        // 按有无符号 / 长度取出参数并转换。
        // 关键细节：有符号分支里先把值取绝对值、再把 negative 标志传下去，
        // 这样只维护一套无符号转换逻辑（也避开了 INT_MIN 取反溢出）。
        if ((*format == 'i') || (*format == 'd')) {
          // 有符号：d / i
          if (flags & FLAGS_LONG_LONG) {
#if defined(PRINTF_SUPPORT_LONG_LONG)
            const long long value = va_arg(va, long long);
            idx = _ntoa_long_long(out, buffer, idx, maxlen, (unsigned long long)(value > 0 ? value : 0 - value), value < 0, base, precision, width, flags);
#endif
          }
          else if (flags & FLAGS_LONG) {
            const long value = va_arg(va, long);
            idx = _ntoa_long(out, buffer, idx, maxlen, (unsigned long)(value > 0 ? value : 0 - value), value < 0, base, precision, width, flags);
          }
          else {
            const int value = (flags & FLAGS_CHAR) ? (char)va_arg(va, int) : (flags & FLAGS_SHORT) ? (short int)va_arg(va, int) : va_arg(va, int);
            idx = _ntoa_long(out, buffer, idx, maxlen, (unsigned int)(value > 0 ? value : 0 - value), value < 0, base, precision, width, flags);
          }
        }
        else {
          // 无符号：u / x / X / o / b
          if (flags & FLAGS_LONG_LONG) {
#if defined(PRINTF_SUPPORT_LONG_LONG)
            idx = _ntoa_long_long(out, buffer, idx, maxlen, va_arg(va, unsigned long long), false, base, precision, width, flags);
#endif
          }
          else if (flags & FLAGS_LONG) {
            idx = _ntoa_long(out, buffer, idx, maxlen, va_arg(va, unsigned long), false, base, precision, width, flags);
          }
          else {
            const unsigned int value = (flags & FLAGS_CHAR) ? (unsigned char)va_arg(va, unsigned int) : (flags & FLAGS_SHORT) ? (unsigned short int)va_arg(va, unsigned int) : va_arg(va, unsigned int);
            idx = _ntoa_long(out, buffer, idx, maxlen, value, false, base, precision, width, flags);
          }
        }
        format++;
        break;
      }
#if defined(PRINTF_SUPPORT_FLOAT)
      case 'f' :
      case 'F' :
        if (*format == 'F') flags |= FLAGS_UPPERCASE;
        idx = _ftoa(out, buffer, idx, maxlen, va_arg(va, double), precision, width, flags);
        format++;
        break;
#if defined(PRINTF_SUPPORT_EXPONENTIAL)
      case 'e':
      case 'E':
      case 'g':
      case 'G':
        if ((*format == 'g')||(*format == 'G')) flags |= FLAGS_ADAPT_EXP;
        if ((*format == 'E')||(*format == 'G')) flags |= FLAGS_UPPERCASE;
        idx = _etoa(out, buffer, idx, maxlen, va_arg(va, double), precision, width, flags);
        format++;
        break;
#endif  // PRINTF_SUPPORT_EXPONENTIAL
#endif  // PRINTF_SUPPORT_FLOAT
      case 'c' : {
        unsigned int l = 1U;
        // 前导空格补位（宽度 > 1 时把字符推到右边）
        if (!(flags & FLAGS_LEFT)) {
          while (l++ < width) {
            out(' ', buffer, idx++, maxlen);
          }
        }
        // 输出字符本身
        out((char)va_arg(va, int), buffer, idx++, maxlen);
        // 尾部空格补位（左对齐时）
        if (flags & FLAGS_LEFT) {
          while (l++ < width) {
            out(' ', buffer, idx++, maxlen);
          }
        }
        format++;
        break;
      }

      // XyOS 扩展：'%a' = 8 位 ANSI/UTF-8 字符串（见 XyWdk\include\xyos_inline.h 的约定）。
      // 故意与 '%s' 落在同一段实现里：当前两者都按 char* 处理；
      // 分开列 case 是为了将来能把 '%s' 改成宽字符而不影响已有的 '%a' 调用点。
      case 'a' :
      case 's' : {
        const char* p = va_arg(va, char*);
        // 空指针降级成 "(null)"：日志/调试打印绝不能因为一个空字符串指针
        // 就去解引用（_strnlen_s 会在 NULL 上读地址 0，Ring-0 里等于立刻 #PF）。
        if (p == NULL) {
          p = "(null)";
        }
        unsigned int l = _strnlen_s(p, precision ? precision : (size_t)-1);
        // 先用安全 strlen 算出长度（受精度限制），才能在左侧补位
        if (flags & FLAGS_PRECISION) {
          l = (l < precision ? l : precision);
        }
        if (!(flags & FLAGS_LEFT)) {
          while (l++ < width) {
            out(' ', buffer, idx++, maxlen);
          }
        }
        // 逐字符输出字符串（带精度上限时输出到 precision 个字符为止）
        while ((*p != 0) && (!(flags & FLAGS_PRECISION) || precision--)) {
          out(*(p++), buffer, idx++, maxlen);
        }
        // 尾部空格补位（左对齐时）
        if (flags & FLAGS_LEFT) {
          while (l++ < width) {
            out(' ', buffer, idx++, maxlen);
          }
        }
        format++;
        break;
      }

      case 'p' : {
        width = sizeof(void*) * 2U;
        flags |= FLAGS_ZEROPAD | FLAGS_UPPERCASE;
#if defined(PRINTF_SUPPORT_LONG_LONG)
        const bool is_ll = sizeof(uintptr_t) == sizeof(long long);
        if (is_ll) {
          idx = _ntoa_long_long(out, buffer, idx, maxlen, (uintptr_t)va_arg(va, void*), false, 16U, precision, width, flags);
        }
        else {
#endif
          idx = _ntoa_long(out, buffer, idx, maxlen, (unsigned long)((uintptr_t)va_arg(va, void*)), false, 16U, precision, width, flags);
#if defined(PRINTF_SUPPORT_LONG_LONG)
        }
#endif
        format++;
        break;
      }

      // XyOS 扩展：'%r' = UEFI EFI_STATUS（UINTN，宽度与 uintptr_t 相同）。
      // 裸机侧拿不到 EFI_STATUS_TO_STRING 之类的状态名表，因此按指针宽度
      // 输出带 0x 前缀的十六进制值，供日志里直接对状态码。
      // 注意 width 要额外 +2：_ntoa_format 把 “0x” 也算进字段宽度，
      // 不 +2 就会为了塞前缀而挤掉两位有效数字。
      case 'r' : {
        width = sizeof(void*) * 2U + 2U;
        flags |= FLAGS_ZEROPAD | FLAGS_HASH;
        flags &= ~FLAGS_UPPERCASE;   // 小写 0x + 小写十六进制数字（%X 的写法另用）
#if defined(PRINTF_SUPPORT_LONG_LONG)
        const bool is_ll_status = sizeof(uintptr_t) == sizeof(long long);
        if (is_ll_status) {
          idx = _ntoa_long_long(out, buffer, idx, maxlen, (uintptr_t)va_arg(va, uintptr_t), false, 16U, precision, width, flags);
        }
        else {
#endif
          idx = _ntoa_long(out, buffer, idx, maxlen, (unsigned long)((uintptr_t)va_arg(va, uintptr_t)), false, 16U, precision, width, flags);
#if defined(PRINTF_SUPPORT_LONG_LONG)
        }
#endif
        format++;
        break;
      }

      case '%' :
        out('%', buffer, idx++, maxlen);
        format++;
        break;

      default :
        out(*format, buffer, idx++, maxlen);
        format++;
        break;
    }
  }

  // 写入字符串结尾符。注意 idx 可能已超过 maxlen（被截断），
  // 所以用 (idx < maxlen ? idx : maxlen - 1U) 把结尾符写到缓冲区最后一个字节，
  // 保证“即使截断，结果也是合法 C 字符串”（这是 snprintf 安全性的关键一步）。
  out((char)0, buffer, idx < maxlen ? idx : maxlen - 1U, maxlen);

  // 返回已写入的字符数（不含结尾 \0），用于“长度不够”判断和两段式分配
  return (int)idx;
}


///////////////////////////////////////////////////////////////////////////////

/**
 * @brief 微型 printf 的入口：格式化后逐字符通过 _putchar 输出。
 * @param format 格式字符串。
 * @return 写出的字符数（不含结尾 0）。
 *
 * @details
 * 这里那个 `char buffer[1]` 是故意写的最小“哑缓冲区”：
 * printf 使用 _out_char 回调，字符根本不会写进这个数组，
 * 它只是为了满足 _vsnprintf 对 buffer 参数的类型要求（防止 NULL 解引用）。
 */
int printf_(const char* format, ...)
{
  va_list va;
  va_start(va, format);
  char buffer[1];
  const int ret = _vsnprintf(_out_char, buffer, (size_t)-1, format, va);
  va_end(va);
  return ret;
}


/**
 * @brief 微型 sprintf：把结果格式化进缓冲区（不做边界检查，有溢出风险）。
 * @param buffer 目标缓冲区，必须足够大。
 * @param format 格式字符串。
 * @return 写入的字符数（不含结尾 0）。
 *
 * @warning maxlen 传的是 (size_t)-1（无限制），因此 _out_buffer 不会做任何越界保护。
 *          内核代码请优先使用 snprintf_。
 */
int sprintf_(char* buffer, const char* format, ...)
{
  va_list va;
  va_start(va, format);
  const int ret = _vsnprintf(_out_buffer, buffer, (size_t)-1, format, va);
  va_end(va);
  return ret;
}


/**
 * @brief 微型 snprintf：带长度限制的格式化输出（内核中最常用的安全版本）。
 * @param buffer 目标缓冲区。
 * @param count  可写入的最大字符数（包含结尾 0）。
 * @param format 格式字符串。
 * @return 本应写入的字符数；返回值 >= count 表示被截断。
 *
 * @note 即使发生截断，缓冲区也会被正确地以 0 结尾（见 _vsnprintf 的结尾处理），
 *       因此可以安全地拿去当字符串使用。
 */
int snprintf_(char* buffer, size_t count, const char* format, ...)
{
  va_list va;
  va_start(va, format);
  const int ret = _vsnprintf(_out_buffer, buffer, count, format, va);
  va_end(va);
  return ret;
}


/**
 * @brief 微型 vprintf：直接接收 va_list 并输出到 _putchar。
 * @param format 格式字符串。
 * @param va     已通过 va_start 初始化的参数列表。
 * @return 写出的字符数。
 */
int vprintf_(const char* format, va_list va)
{
  char buffer[1];
  return _vsnprintf(_out_char, buffer, (size_t)-1, format, va);
}


/**
 * @brief 微型 vsnprintf：直接接收 va_list 的缓冲区版本。
 * @param buffer 目标缓冲区。
 * @param count  可写入的最大字符数（包含结尾 0）。
 * @param format 格式字符串。
 * @param va     已通过 va_start 初始化的参数列表。
 * @return 本应写入的字符数；返回值 >= count 表示被截断。
 *
 * @note 本函数直接转调 _vsnprintf，不涉及 va_start/va_end，
 *       因此调用方必须自己保证 va 的生命周期。
 */
int vsnprintf_(char* buffer, size_t count, const char* format, va_list va)
{
  return _vsnprintf(_out_buffer, buffer, count, format, va);
}


/**
 * @brief 带用户回调的 printf：一次调用即可指定输出去向。
 * @param out    每产生一个字符就调一次的回调（字符, 用户指针）。
 * @param arg    用户数据指针，原样透传给 out。
 * @param format 格式字符串。
 * @return 送往回调的字符数。
 *
 * @details
 * 这里把“回调 + 用户数据”打包成 out_fct_wrap_type 结构体，
 * 再把它的地址强转为 char* 当作 buffer 传进去；
 * _out_fct 回调里再强转回结构体指针取出用户回调。
 * 这是不用全局变量就能在格式化过程中携带用户上下文的经典手法。
 */
int fctprintf(void (*out)(char character, void* arg), void* arg, const char* format, ...)
{
  va_list va;
  va_start(va, format);
  const out_fct_wrap_type out_fct_wrap = { out, arg };
  const int ret = _vsnprintf(_out_fct, (char*)(uintptr_t)&out_fct_wrap, (size_t)-1, format, va);
  va_end(va);
  return ret;
}
