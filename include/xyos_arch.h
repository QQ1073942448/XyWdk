/**
 * @file xyos_arch.h
 * @brief XyOS 裸机 DDK —— x86_64 硬件抽象层（CPU 快照与中断回调契约）
 *
 * @details
 * ============================================================================
 * 【本文件的作用】
 * ============================================================================
 * `xyos_def.h` 描述的是"软件与软件之间"的契约（IRP、驱动对象）。
 * 本文件描述的是"软件与 CPU 硬件之间"的契约 —— 也就是中断/异常发生时，
 * 汇编入口按固定顺序压栈所形成的那个结构体。
 *
 * 【为什么需要这个结构体，而且必须逐字节匹配】
 *   x86_64 在发生中断时会由 CPU 自动压入 `SS/RSP/RFLAGS/CS/RIP`（以及可能的
 *   `ErrorCode`），随后微内核的汇编入口 `IsrCommonEntry` 再手工 `push` 全部
 *   通用寄存器并执行 `fxsave64`。这份栈上布局一旦确定，C 层就可以把栈指针
 *   直接 `reinterpret_cast` 成 `XYOS_TRAP_FRAME*` 并按下标访问寄存器。
 *
 *   代价是：**字段顺序与总尺寸被汇编代码硬编码**。任何字段增删、顺序调整、
 *   或对齐方式变化，都会让 C 层读到的"Rip"其实是"Cs"。因此本结构体末尾
 *   有 `static_assert(sizeof(...) == 704)` 编译期锁。
 *
 * 【为什么用匿名 union 包每一组寄存器】
 *   同一个物理寄存器在不同位宽视角下名字不同（RAX/EAX/AX/AL）。用匿名
 *   union 之后四种宽度都能直接访问，且**完全不改变内存布局**（union 的
 *   成员共享首地址）。这既方便调试器阅读，也让 ISR 能写
 *   `Frame->Al ^= 0x20;` 这种细粒度代码，而不必手写位运算。
 *
 * @version 2.0.0
 * @copyright Copyright (c) XyOS Core Team. All rights reserved.
 */

#pragma once
#include "xyos_def.h"

/**
 * @defgroup xyos_trap_frame 硬件中断上下文（Trap Frame）
 * @brief x86_64 中断/异常发生瞬间的全量 CPU 寄存器快照
 *
 * @details
 * 当 ISR（中断服务例程）被触发时，内核把 CPU 被中断那一瞬间的所有物理
 * 寄存器状态打包成此结构，并把它作为**唯一参数**递给 C 层。
 * 驱动拿到的就是同一份数据的指针。
 * @{
 */

/**
 * 【为什么这里保留 `#pragma pack(1)`】
 *   本结构体所有成员本身都是 1/8 字节自然对齐的（`FxArea` 是 528 字节 =
 *   16 的整数倍，其后的成员全是 8 字节宽），所以 pack(1) 与自然对齐
 *   **产生完全相同的布局**（两者都是 704 字节、偏移完全一致）。
 *
 *   保留 pack(1) 的唯一理由是"防御未来"：如果以后有人在中间插入了一个
 *   `UINT32` 字段，自然对齐会悄悄插入 4 字节填充，而 pack(1) 不会 ——
 *   与汇编栈布局保持一致的是"没有填充"，因此 pack(1) 才是安全默认值。
 *   这与 `XYOS_IRP` 的情况正好相反（那里必须自然对齐才能与内核一致），
 *   两者的取舍依据都是"谁是布局的权威定义者"：本结构体的权威是汇编代码。
 */
#pragma pack(push, 1)

/**
 * @struct XYOS_TRAP_FRAME
 * @brief x86_64 硬件中断发生时的全量寄存器快照（严格匹配底层汇编栈结构）
 */
struct XYOS_TRAP_FRAME {
    /**
     * @brief 浮点与 SIMD 寄存器保存区
     * @details 由汇编入口执行 `fxsave64 [rsp]` 填入，布局由 Intel SDM
     *          的 FXSAVE64 区域定义决定（x87 状态 + MMX + XMM0-15）。
     *
     * 【为什么是 528 字节而不是 512】
     *   `fxsave64` 本身只占 512 字节，但它要求目标地址 16 字节对齐。
     *   补 16 字节填充后，紧随其后的通用寄存器区自然落在 16 字节边界上，
     *   既满足 `fxsave64` 的对齐要求，也满足 x86_64 SysV/MS-ABI 对
     *   栈的 16 字节对齐约定，从而省掉汇编里的一条 `and rsp, -16`。
     */
    UINT8 FxArea[528];

    union { UINT64 Rax; UINT32 Eax; UINT16 Ax; UINT8 Al; }; ///< RAX —— 累加器，也是函数返回值寄存器
    union { UINT64 Rcx; UINT32 Ecx; UINT16 Cx; UINT8 Cl; }; ///< RCX —— 计数寄存器 / 第 1 个整型参数
    union { UINT64 Rdx; UINT32 Edx; UINT16 Dx; UINT8 Dl; }; ///< RDX —— 数据寄存器 / 第 2 个整型参数
    union { UINT64 Rbx; UINT32 Ebx; UINT16 Bx; UINT8 Bl; }; ///< RBX —— 基址寄存器（被调用者保存）
    union { UINT64 Rbp; UINT32 Ebp; UINT16 Bp; UINT8 Bpl; };///< RBP —— 栈帧基址（被调用者保存）
    union { UINT64 Rsi; UINT32 Esi; UINT16 Si; UINT8 Sil; };///< RSI —— 源变址 / 字符串操作源
    union { UINT64 Rdi; UINT32 Edi; UINT16 Di; UINT8 Dil; };///< RDI —— 目的变址 / 字符串操作目标
    union { UINT64 R8;  UINT32 R8d; UINT16 R8w; UINT8 R8b; }; ///< R8  —— 扩展寄存器（第 5 个整型参数）
    union { UINT64 R9;  UINT32 R9d; UINT16 R9w; UINT8 R9b; }; ///< R9  —— 扩展寄存器（第 6 个整型参数）
    union { UINT64 R10; UINT32 R10d; UINT16 R10w; UINT8 R10b; };///< R10 —— 扩展寄存器（调用者保存）
    union { UINT64 R11; UINT32 R11d; UINT16 R11w; UINT8 R11b; };///< R11 —— 扩展寄存器（调用者保存）
    union { UINT64 R12; UINT32 R12d; UINT16 R12w; UINT8 R12b; };///< R12 —— 扩展寄存器（被调用者保存）
    union { UINT64 R13; UINT32 R13d; UINT16 R13w; UINT8 R13b; };///< R13 —— 扩展寄存器（被调用者保存）
    union { UINT64 R14; UINT32 R14d; UINT16 R14w; UINT8 R14b; };///< R14 —— 扩展寄存器（被调用者保存）
    union { UINT64 R15; UINT32 R15d; UINT16 R15w; UINT8 R15b; };///< R15 —— 扩展寄存器（被调用者保存）

    UINT64 Vector;      ///< 触发此次中断/异常的硬件向量号（0-255；0-31 为 CPU 保留异常）
    UINT64 ErrorCode;   ///< CPU 自动压入的错误码；无错误码的向量由汇编层补 0 以统一布局
    UINT64 Rip;         ///< 中断发生瞬间的指令指针（返回时从此处继续执行）
    UINT64 Cs;          ///< 发生中断时的代码段选择子（用于判断是否跨特权级）
    UINT64 Rflags;      ///< 发生中断时的 CPU 状态标志快照（含 IF/DF/IOPL 等关键位）
    UINT64 Rsp;         ///< 发生中断瞬间的栈顶指针（跨特权级时才有意义）
    UINT64 Ss;          ///< 发生中断时的栈段选择子（跨特权级时才有意义）
};

#pragma pack(pop)

/** @} */

/**
 * @brief 硬件中断与异常处理回调函数签名
 *
 * @param[in] Frame 硬件中断发生时的 CPU 全量寄存器现场快照（位于内核栈上）
 * @return `nullptr` 表示"按原样恢复现场，继续被中断的代码"；
 *         返回非空指针表示"用这份新现场替换旧现场"。
 *
 * @note 返回非空指针是本内核实现**软件中断重定向**与**缺页修复**的机制：
 *       汇编入口看到非空返回值，就直接把它当作新的栈顶现场恢复，
 *       于是 `Rip` 可以被改写成另一条指令的地址（跳过故障指令），
 *       或整份现场被换成另一个线程的（实现上下文切换）。
 *
 * @warning 回调运行在**中断上下文**：不得阻塞、不得调用 `XySleep()`、
 *          不得创建线程、不得长时间持锁。否则下一个中断会被拖延甚至丢失。
 */
typedef XYOS_TRAP_FRAME* (*XYOS_ISR_CALLBACK)(XYOS_TRAP_FRAME* Frame);

#ifdef __cplusplus
/**
 * @name 中断现场 ABI 编译期护栏
 * @brief 汇编代码按固定偏移写这块栈内存，尺寸/对齐漂移必须在编译期就被拦下。
 * @{
 */
static_assert(sizeof(XYOS_TRAP_FRAME) == 704,
              "XYOS_TRAP_FRAME 尺寸漂移！汇编入口按 704 字节的固定布局压栈，"
              "尺寸变化会让 C 层把 Cs 当成 Rip 读取。");
static_assert(sizeof(XYOS_TRAP_FRAME) % 16 == 0,
              "XYOS_TRAP_FRAME 必须是 16 字节的整数倍，否则 fxsave64 与栈对齐约定会被破坏。");
/** @} */
#endif // __cplusplus