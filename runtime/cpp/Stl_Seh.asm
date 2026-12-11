;!==============================================================================
;! @file    Stl_Seh.asm
;! @brief   XyOS C++ 运行时的软件异常跳板（把 C++ 异常语义映射为内核 SEH）
;! @details
;!          本文件只导出一个函数：AsmRaiseSoftwareException(ErrorCode, ContainerName)。
;!          bstd 的所有容器（vector / list / forward_list / unordered_map / thread）
;!          在遇到**编程逻辑错误**时都调用它，例如：
;!            - vector::at / front / back 下标越界        -> 0xE0000001 ~ 0xE0000003
;!            - unordered_map 扩容 OOM / 下标兜底          -> 0xE0000004 / 0xE0000005
;!            - list / forward_list 空表强读、OOM          -> 0xE0000008
;!            - thread 创建/join/detach/析构违规           -> 0xE0000100 ~ 0xE0000106
;!
;! @section why_asm 为什么这个函数必须用汇编实现，而不是写成 C/C++？
;!
;!          1. **必须完全绕开 MSVC 的优化与代码生成**。
;!             这个函数的全部职责就是"精确地把两个参数放在内核约定的位置上，
;!             然后触发一条特权指令"。MSVC 在 /O2 下会做很多事：给函数加
;!             prolog/epilog、保存/恢复非易失寄存器、甚至因为看到 `int 2Fh`
;!             之后有 `ret` 而对周围代码做重排序。任何一条多余指令都可能
;!             改变 TrapFrame 的内容（内核是从 TrapFrame 里取错误码和名字的），
;!             从而让崩溃报告指向错误的位置。手写汇编可以保证**生成的机器码
;!             与我们写的指令一一对应**，没有任何"编译器自由发挥"的余地。
;!
;!          2. **必须保证 RAX / RDX 在内核接管的那一刻是确定的**。
;!             本项目与内核的约定是（详见 @ref contract）：
;!               RAX <- ErrorCode, RDX <- ContainerName
;!             用 C++ 写，编译器完全有权把 RDX 挪到别的寄存器、或认为
;!             "这个值在后面不再使用"而不去设置它。汇编则是指令级确定。
;!
;!          3. **这条路径绝对不能有栈帧、不能申请内存、不能调用任何函数**。
;!             本函数在 OOM 与越界时被调用，此刻内核状态可能已经不可信；
;!             任何一次函数调用（哪怕是 memset）都可能再次踩到同一个坑，
;!             把"一次可诊断的异常"变成"连锁崩溃、现场丢失"。
;!             汇编版本只有 3 条指令，零栈操作，是这条路径上唯一安全的选择。
;!
;!          4. **不能用 C++ 的 throw**。裸机内核没有 unwind 表、没有
;!             __CxxThrowException、没有栈展开运行时；而且一旦开始栈展开，
;!             栈上的 spin_lock_guard 析构函数会执行、RAII 会在一个已经
;!             不一致的内核状态上做清理，风险远大于收益。因此本项目的策略是：
;!             把 C++ 的异常语义**映射成内核 SEH**，由 kernel_try / kernel_except
;!             在**线程栈的边界处**统一接管，而不是在抛点展开。
;!
;! @section contract 与内核的寄存器/栈约定（修改前务必读完）
;!
;!          x64 Microsoft 调用约定在**进入函数时**：
;!            RCX = 第 1 个参数 = ErrorCode
;!            RDX = 第 2 个参数 = ContainerName（只读字符串指针）
;!          本函数把 ErrorCode 复制到 RAX（内核习惯从 RAX 取"异常/状态码"），
;!          并保持 RDX **原封不动**。随后执行 int 2Fh 陷入内核。
;!          内核的软件异常处理器会：
;!            - 从 TrapFrame.Rax 取出错误码；
;!            - 从 TrapFrame.Rdx 取出容器名字符串，直接写进 BugCheck 报告；
;!            - 查找当前线程注册的 SEH 护甲：若有 kernel_try 块，则把控制流
;!              转到 kernel_except；否则触发 BugCheck（蓝屏）并转储现场。
;!          因此：**RDX 在 int 2Fh 之前绝不能被改写**。这是本文件唯一的
;!          不可违反的约束，任何"顺手清理一下寄存器"的改动都会让崩溃报告
;!          丢失容器名，直接毁掉可诊断性。
;!
;! @note  本文件必须是 **UTF-8 无 BOM + CRLF**。ml64.exe 不识别 UTF-8 BOM，
;!        会在文件开头报 "error A2044: invalid character in file"。
;!        这一点与 C 运行时项目的 Asm.asm 完全一致，请勿"顺手"给本文件加 BOM。
;! @note  注释用分号 ';'（MASM 唯一的注释符，不支持 /* */ 或 //），
;!        以 ';!' 开头的是 Doxygen 文档注释（由 docs/asm_comment_filter.py
;!        在生成文档时转换成 '//!'）。
;! @version 1.1.0
;!==============================================================================

.code

;!------------------------------------------------------------------------------
;! @brief  触发一次内核软件异常（不返回）
;! @param  ErrorCode     内核自定义错误码。本项目约定高 4 位为 0xE 标识
;!                       "内核软件异常"，低 28 位为具体分类（见文件头表格）。
;! @param  ContainerName 出错容器/子系统的实名（静态字符串字面量）。
;!                       必须是**编译期常量字符串**，因为崩溃转储可能在
;!                       堆已经完全不可信的情况下读取它。
;! @return 无。正常路径下本函数不会返回到调用者：要么内核把控制流转到
;!         已注册的 kernel_except，要么触发 BugCheck。
;! @note   函数声明必须是 `extern "C"`，否则 C++ 会把名字修饰成
;!         `?AsmRaiseSoftwareException@@YAX_KPEBD@Z` 之类，汇编导出的
;!         裸符号 `AsmRaiseSoftwareException` 就链接不上。
;!------------------------------------------------------------------------------
AsmRaiseSoftwareException PROC
    ; x64 传参约定:
    ;   RCX = ErrorCode
    ;   RDX = ContainerName (字符指针)

    ; 将 ErrorCode 存入 RAX（兼容内核从 TrapFrame.Rax 取自定义异常码的习惯）
    ; 注意：这里刻意用 mov 而不是 xchg —— xchg 会顺带改掉 RDX，
    ;       而那正是我们绝不能碰的容器名指针。
    mov rax, rcx

    ; RDX 原封不动，稍后内核在 TrapFrame.Rdx 中即可提取容器名称。

    ; 陷入内核的软件异常入口（XyOS 约定的向量 0x2F）。
    ; 这是一条**特权/陷门指令**，执行后 CPU 会自动构造 TrapFrame 并跳进
    ; 内核的异常分发器；返回地址、RAX、RDX 都会被完整保存下来，
    ; 这正是"用最少的指令把最完整现场交给内核"的关键。
    int 2Fh

    ; 理论上执行不到这里：内核要么跳去 kernel_except，要么已经 BugCheck。
    ; 保留 ret 的作用是兜底 —— 若某个裁剪版内核把 0x2F 处理成"忽略并返回"，
    ; 至少函数能正常返回到调用者，而不是让栈失衡引发二次崩溃。
    ret
AsmRaiseSoftwareException ENDP

END