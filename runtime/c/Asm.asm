; ==============================================================================
; 纯 C 运行时 (CRT) 底层汇编实现 
;
; @file    Asm.asm
; @brief   XyCRT 的 x64 底层内存/字符串例程汇编实现（MASM，ml64.exe 编译）。
;
; @details
; 本文件是 XyCRT（XyOs 裸机 C 运行时）的“地基”。它用纯汇编实现了
; memset / memcpy / memmove / memcmp / strlen / strcmp / strncmp / strcpy /
; strncpy / strstr / strchr 以及编译器隐式依赖的 __chkstk，一共 12 个符号。
;
; @par 为什么这些函数必须用汇编写（而不是用 C 写）
; 1) **规避 MSVC 的编译器内建(intrinsic)与优化陷阱**：
;    在 /O2 下，MSVC 会把这些函数名识别为编译器内建函数。如果你用 C 语言实现
;    `void* memcpy(void* d, const void* s, size_t n){ ... }`，编译器可能把函数体
;    内部的循环再次展开成对 memcpy 的调用，形成**自递归**，轻则性能雪崩，
;    重则无限递归爆栈。用汇编实现则完全脱离编译器的这条优化路径。
; 2) **保证确切存在这些符号**：即使你没写 memcpy，编译器也会因为“结构体拷贝、
;    数组初始化、大对象复制”等语法自动合成对 memcpy/memset 的调用；链接器在
;    优化栈分配时还会自动合成对 __chkstk 的调用。裸机环境没有 CRT 提供它们，
;    必须由我们提供，否则链接期出现 LNK2001/undefined reference。
; 3) **不引入任何 CRT/libc 依赖**：实现里只用 CPU 指令，不调用任何库函数，
;    因此整个库可以在 UEFI 内核态、纯裸机、bootloader 等任意环境下运行。
; 4) **可预测的性能**：用 `rep stosb / rep movsb / repe cmpsb` 这类串操作指令，
;    在现代 x64 CPU（支持 ERMSB/FSRM）上由微码硬件加速，比手写 C 循环更快，
;    且代码体积只有几十字节（对内核镜像大小敏感的场景非常关键）。
;
; @par x64 (Microsoft/Windows/UEFI) 调用约定要点
; - 前 4 个整型/指针参数依次放入 **RCX, RDX, R8, R9**（浮点用 XMM0-3）；
; - 返回值放 **RAX**（指针/整数）；
; - **RBX, RBP, RDI, RSI, R12-R15 是非易失寄存器**：被调用方如果要改，
;   必须先 push 保存、返回前 pop 恢复（本文件每个函数都严格遵守）；
; - **RAX, RCX, RDX, R8-R11 是易失寄存器**：可以随意破坏；
; - 调用前 RSP 必须 16 字节对齐，且调用指令会压入 8 字节返回地址；
;   因此本文件内的 push/pop 都成对出现，保证栈平衡；
; - **方向标志 DF 在函数入口必须是 0，返回时也必须为 0**。本文件除 memmove
;   的反向拷贝段外从不设置 DF，反向拷贝段结束后立刻 `cld` 复位，满足约定。
;
; @par 符号导出与命名
; - MASM 中 `name PROC` 声明的过程默认就是 PUBLIC（可被链接器导出），
;   因此 memset/memcpy 等虽然没有显式写 PUBLIC，实际已经是全局符号；
; - 通过 `option casemap:none` 关闭大小写折叠，保证导出的符号名严格等于
;   源码里写的小写名字，导出为**无修饰名**（不是 C++ 的 ?memset@@... 形式），
;   这样 MSVC 编译器合成的调用、C 代码、C++ 代码都能直接解析到这些符号；
; - 已用 dumpbin /symbols 验证：导出名为 memset/memcpy/.../__chkstk，无下划线前缀。
;
; @par 与内存对齐无关的安全设计
; 本实现刻意**不使用 SSE/AVX 的 movdqu/movntdq** 等宽指令，理由：
; - 避免跨页访问、非对齐访问带来的异常与性能陷阱（内核态缺页异常极难排查）；
; - 避免引入对 XMM 寄存器的保存需求（在中断上下文/浮点状态未初始化时不能碰 XMM）；
; - `rep movsb/stosb` 在支持 ERMSB 的 CPU 上性能已足够，且不需要任何运行时检测。
;
; @note 编码说明（本文件是整个仓库中唯一的例外）：
;       本仓库其它源文件统一保存为 **UTF-8 with BOM（带签名 UTF-8）**，
;       但 **Asm.asm 必须保存为不带 BOM 的 UTF-8**。
;       原因是 ml64.exe（MASM 汇编器）不会跳过 BOM，它会直接把开头 3 个字节
;       EF BB BF 当成代码解析，并立即报错：
;           Asm.asm(1): error A2044: invalid character in file
;       而 ml64.exe 对**不带 BOM** 的 UTF-8 中文注释（只要在 `;` 之后）解析完全正常。
;       因此这里是 "UTF-8 无 BOM"，而不是省略了编码转换——请勿给它加 BOM，
;       否则 XyOs 的整个构建会在这里中断。
; @note 仅供 x64 使用（UEFI x64 / Windows x64）。32 位平台请使用 C 后备实现
;       （见 MemPortable.c），因为本文件的寄存器约定完全基于 Microsoft x64 ABI。
; ==============================================================================

; 关闭 MASM 的大小写折叠：标识符区分大小写，导出的符号名与源码完全一致
; （ml64 默认行为可能受 /Cp /Cx 开关影响，显式声明可保证构建结果稳定可复现）。
option casemap:none

.code

; -----------------------------------------------------------------------------
; void* memset(void* dst, int c, size_t n);
; -----------------------------------------------------------------------------
; @brief 用指定字节填充一块内存（等价于 C 标准库 memset）。
; @param RCX  dst —— 目标内存起始地址。
; @param RDX  c   —— 填充用的字节值；按 C 标准只取最低 8 位（DL），高位忽略。
; @param R8   n   —— 要填充的字节数。
; @return RAX —— 原样返回 dst（C 标准要求返回目标首地址，便于链式调用）。
;
; @details
; 核心是 `rep stosb`：把 AL 重复写入 ES:[RDI] 共 RCX 次，由 CPU 微码完成，
; 比任何手写 C 循环都快，且不产生分支预测失败。
; 之所以先把 `mov r9, rdi` 暂存，是因为 `rep stosb` 会**递增 RDI**，
; 执行完毕后 RDI 已经指向填充区末尾，无法再用来返回首地址，故借用 R9 中转。
; R9 是易失寄存器，无需保存，正好用于临时存放。
;
; @note 本函数不执行 `cld`：Microsoft x64 ABI 保证函数入口处 DF=0，
;       并且要求返回时 DF 仍为 0；本函数未修改 DF，故天然满足约定。
; @note n=0 时 `rep stosb` 会立即结束（RCX=0），不会写任何字节，行为安全。
; @warning 调用方必须保证 [dst, dst+n) 是有效可写内存；本函数不做任何检查，
;          越界访问会直接触发内核缺页异常。
memset PROC
    push rdi
    mov rdi, rcx      ; rdi = dst
    mov al, dl        ; al = c
    mov rcx, r8       ; rcx = n
    mov r9, rdi       ; 保存 dst 以便返回
    rep stosb         ; 字节填充
    mov rax, r9       ; 返回 dst
    pop rdi
    ret
memset ENDP

; -----------------------------------------------------------------------------
; void* memcpy(void* dst, const void* src, size_t n);
; -----------------------------------------------------------------------------
; @brief 从源地址拷贝一块内存到目标地址（等价于 C 标准库 memcpy）。
; @param RCX  dst —— 目标地址。
; @param RDX  src —— 源地址。
; @param R8   n   —— 要拷贝的字节数。
; @return RAX —— 原样返回 dst。
;
; @details
; 用 `rep movsb` 完成字节级拷贝（DS:[RSI] → ES:[RDI]，重复 RCX 次）。
; - 先 `push rdi / push rsi` 保存这两个**非易失寄存器**：因为 `rep movsb`
;   会破坏 RDI/RSI，若不保存，调用方（如编译器生成的代码）会拿到被改坏的寄存器，
;   从而在内核里引发极难定位的随机故障；
; - `mov r9, rdi` 同样是为了记住起始地址：拷贝结束后 RDI 已移动到末尾，
;   只能借助 R9 返回原始 dst。
;
; @warning **区域重叠时行为未定义**（与 C 标准一致）。如果 src 和 dst 有重叠，
;          必须改用 memmove；内核里因结构体内存搬移重叠而踩坏数据的 Bug 非常常见，
;          建议对来源不确定的拷贝一律使用 memmove。
; @note 本实现不要求地址对齐，任意字节对齐均可正确工作。
memcpy PROC
    push rdi
    push rsi
    mov rdi, rcx      ; rdi = dst
    mov rsi, rdx      ; rsi = src
    mov rcx, r8       ; rcx = n
    mov r9, rdi       ; 保存 dst 以便返回
    rep movsb         ; 字节拷贝
    mov rax, r9       ; 返回 dst
    pop rsi
    pop rdi
    ret
memcpy ENDP

; -----------------------------------------------------------------------------
; void* memmove(void* dst, const void* src, size_t n);
; -----------------------------------------------------------------------------
; @brief 安全的内存拷贝：即使 src 与 dst 区域重叠也能得到正确结果（等价 memmove）。
; @param RCX  dst —— 目标地址。
; @param RDX  src —— 源地址。
; @param R8   n   —— 要拷贝的字节数。
; @return RAX —— 原样返回 dst。
;
; @details
; 分三种情况处理，这正是 memmove 相对 memcpy 的全部价值：
; 1) `n == 0` 或 `dst == src`：无事可做，直接返回（避免无意义的开销）；
; 2) `dst < src` 或 `dst >= src + n`：目标完全落在源之前/之后，重叠不存在，
;    正向拷贝（`cld` + `rep movsb`）即可；
; 3) 其余情况，即 **dst 位于 src 内部靠后的位置**（src < dst < src+n）：
;    正向拷贝会把还没读到的源数据覆盖掉，因此必须从**尾部向头部**反向拷贝：
;    先把 RDI/RSI 各自加上 n 再减 1，指向最后一个字节，`std` 置位方向标志，
;    `rep movsb` 自动递减，拷完立刻 `cld` 复位 DF=0。
;
; @warning 忘记 `cld` 是汇编里最经典的内核级事故：DF 一旦残留为 1，返回后
;          调用方所有的串操作、甚至编译器生成的 memcpy 都会“反向遍历内存”，
;          表现为莫名其妙的越界写与蓝屏。此处第 69 行的 `cld` 绝不能删。
memmove PROC
    push rdi
    push rsi
    mov rdi, rcx
    mov rsi, rdx
    mov rcx, r8
    mov r9, rdi

    test rcx, rcx
    jz _memmove_done

    cmp rdi, rsi
    je _memmove_done
    jb _memmove_fwd

    mov rax, rsi
    add rax, rcx
    cmp rdi, rax
    jae _memmove_fwd

    add rdi, rcx
    dec rdi            
    add rsi, rcx
    dec rsi            
    std
    rep movsb
    cld                ; 必须恢复 DF=0
    jmp _memmove_ret

_memmove_fwd:
    cld                
    rep movsb

_memmove_ret:
_memmove_done:
    mov rax, r9        
    pop rsi
    pop rdi
    ret
memmove ENDP

; -----------------------------------------------------------------------------
; int memcmp(const void* s1, const void* s2, size_t n);
; -----------------------------------------------------------------------------
; @brief 按无符号字节比较两块内存（等价于 C 标准库 memcmp）。
; @param RCX  s1 —— 第一块内存。
; @param RDX  s2 —— 第二块内存。
; @param R8   n  —— 最多比较的字节数。
; @return RAX —— 相等返回 0；不等返回第一个不同字节的差（s1[i] - s2[i]，有符号）。
;
; @details
; - `xor rax, rax` 先把返回值预置 0：如果 n==0 或所有字节都相同，直接就是“相等”；
; - `repe cmpsb` = “相等则重复比较字节”：只要当前字节相同且 RCX>0 就继续，
;   一旦出现不同则提前结束（RCX 也会随之递减）；
; - 循环结束后用 `je` 判断 ZF：ZF=1 说明是“比较完 n 个字节都相同”而退出，
;   直接返回 0；否则说明中途遇到不同字节，此时 **RSI/RDI 已经各自前进到下一字节**，
;   所以要用 `[rdi-1]` / `[rsi-1]` 回退一格取回真正不同的那个字节，
;   用 `movzx` 做零扩展避免读到高位的垃圾，再 `sub` 得到差值。
;
; @note 返回值只保证“符号正确”（<0 / 0 / >0），并不保证是 -1/0/1；这也是 C 标准
;       允许的实现方式，因此调用方不要写出 `if (memcmp(...) == 1)` 这种代码。
memcmp PROC
    push rdi
    push rsi
    mov rdi, rcx
    mov rsi, rdx
    mov rcx, r8
    xor rax, rax
    test rcx, rcx
    jz _memcmp_done

    repe cmpsb
    je _memcmp_done

    movzx eax, byte ptr [rdi-1]
    movzx ecx, byte ptr [rsi-1]
    sub eax, ecx
_memcmp_done:
    pop rsi
    pop rdi
    ret
memcmp ENDP

; -----------------------------------------------------------------------------
; size_t strlen(const char* s);
; -----------------------------------------------------------------------------
; @brief 求以 '\0' 结尾的字符串长度（等价于 C 标准库 strlen，不含结尾 '\0'）。
; @param RCX s —— 字符串指针（必须以 '\0' 结尾）。
; @return RAX —— 字符个数。
;
; @details
; 用 `repne scasb`（不相等则重复扫描字节）在一整块内存里找 0 字节：
; - `mov rcx, -1` 把计数器设为“几乎无限大”（0xFFFFFFFFFFFFFFFF），
;   相当于告诉 CPU “一直扫到遇见 '\0' 为止”；
; - `xor al, al` 把 AL 置 0，作为被搜索的目标值；
; - 扫描结束时，`repne scasb` 的语义保证：**RCX 中剩余的是 -1-已扫描字节数**，
;   即 `RCX = -1 - (len+1)`（因为 '\0' 本身也被扫描了一次），
;   所以长度 = `-2 - RCX`。这就是第 118-119 行那两行“魔法算术”的由来，
;   与 C 实现 `while (*s++) n++;` 结果完全一致，但快出一个数量级。
;
; @warning 字符串必须真的有 '\0' 结尾，否则会一直读到未映射的内存并触发缺页异常。
;          内核里处理来自外部（如用户态、磁盘镜像、网络包）的字符串时，
;          应优先使用带长度上限的 strnlen 类接口。
strlen PROC
    push rdi
    mov rdi, rcx
    mov rcx, -1
    xor al, al
    repne scasb
    mov rax, -2       
    sub rax, rcx      
    pop rdi
    ret
strlen ENDP

; ==============================================================================
; 【新增】字符串处理函数 (规避 MSVC 内部函数检查)
; ==============================================================================

; -----------------------------------------------------------------------------
; int strcmp(const char* s1, const char* s2);
; RCX = s1, RDX = s2
; -----------------------------------------------------------------------------
; @brief 比较两个以 '\0' 结尾的字符串（等价于 C 标准库 strcmp）。
; @param RCX s1 —— 第一个字符串。
; @param RDX s2 —— 第二个字符串。
; @return RAX —— 相等返回 0；否则返回首个不同字符的差（s1[i] - s2[i]，有符号）。
;
; @details
; 这里刻意用**手写循环**而不是 `repe cmpsb`，原因是：
; 串操作指令在“短字符串”（内核里绝大多数情况：模块名、GUID 字符串、路径片段）
; 上反而更慢——`repe cmpsb` 有固定的启动开销（微码进入/退出），
; 而手写循环只需几个时钟周期即可完成比较。
; 循环逻辑：
; 1) 用 `movzx` 零扩展取两个字节到 EAX/ECX（避免高位垃圾影响减法）；
; 2) 先判 s1 是否已到 '\0'：到了就跳出，此时 EAX=0，差值为 0-ECX，
;    正好符合“短字符串小于长字符串”的标准语义；
; 3) 再判两字符是否相等：不等就跳出，用 `sub eax, ecx` 得到有符号差值；
; 4) 都通过则各自 `inc` 前进，继续下一轮。
;
; @note 不使用 `repe cmpsb` 还有一个好处：它需要先对 RCX 设置一个巨大的计数，
;       在异常发生（字符串未终止）时更难判断“扫了多远”。
PUBLIC strcmp
strcmp PROC
    push rsi
    push rdi
    mov rdi, rcx
    mov rsi, rdx

_strcmp_loop:
    movzx eax, byte ptr [rdi] ; 加载 s1 当前字符
    movzx ecx, byte ptr [rsi] ; 加载 s2 当前字符
    test al, al               ; s1 遇到 '\0' 结束符了吗？
    jz _strcmp_done           ; 如果遇到了，跳出循环进行最终相减
    cmp al, cl                ; s1 和 s2 当前字符相等吗？
    jne _strcmp_done          ; 如果不相等，跳出循环进行最终相减
    inc rdi                   ; s1++
    inc rsi                   ; s2++
    jmp _strcmp_loop          ; 继续循环

_strcmp_done:
    sub eax, ecx              ; 计算差值 (返回值为 eax)
    pop rdi
    pop rsi
    ret
strcmp ENDP

; -----------------------------------------------------------------------------
; int strncmp(const char* s1, const char* s2, size_t n);
; RCX = s1, RDX = s2, R8 = n
; -----------------------------------------------------------------------------
; @brief 最多比较 n 个字符的字符串比较（等价于 C 标准库 strncmp）。
; @param RCX s1 —— 第一个字符串。
; @param RDX s2 —— 第二个字符串。
; @param R8  n  —— 最多比较的字符数上限。
; @return RAX —— 相等返回 0；否则返回首个不同字符的差（有符号）。
;
; @details
; 与 strcmp 的区别只在多了一个“n 次上限”，用于安全地比较长度未知/外部来源的
; 字符串（例如判断 UEFI 加载选项前缀、比较设备路径片段）。
; - `test r8, r8 / jz _strncmp_equal`：n==0 时按标准必须返回 0（即使两个指针
;   完全无效也不能解引用），这是很多手写实现会漏掉的边界条件；
; - 循环内先比较字符再判断 '\0'：保证“在 n 范围内遇到公共结束符”时返回相等；
; - `dec r8 / jnz`：计数器归零即退出，随后在 `_strncmp_equal` 里把 EAX/ECX
;   同时清零，确保 `sub eax, ecx` 得到 0（而不是残留上一轮的差值）。
;
; @note 该函数只比较前 n 个字符，不保证字符串在 n 内终止——这正是它安全的原因。
PUBLIC strncmp
strncmp PROC
    push rsi
    push rdi
    mov rdi, rcx
    mov rsi, rdx
    
    test r8, r8               ; 检查限制长度 n 是否为 0
    jz _strncmp_equal         ; 如果为 0，直接认为相等返回 0

_strncmp_loop:
    movzx eax, byte ptr [rdi] ; 加载 s1 当前字符
    movzx ecx, byte ptr [rsi] ; 加载 s2 当前字符
    
    cmp al, cl                ; 字符是否相等？
    jne _strncmp_done         ; 如果不相等，跳出循环相减
    
    test al, al               ; 是否遇到字符串结尾 '\0'？
    jz _strncmp_done          ; 如果遇到结尾，结束比较
    
    inc rdi                   ; s1++
    inc rsi                   ; s2++
    dec r8                    ; n--
    jnz _strncmp_loop         ; 如果 n 还没减到 0，继续循环

_strncmp_equal:
    xor eax, eax              ; 耗尽了 n 次比较都完全相等，清零
    xor ecx, ecx

_strncmp_done:
    sub eax, ecx              ; 计算差值返回
    pop rdi
    pop rsi
    ret
strncmp ENDP

; -----------------------------------------------------------------------------
; char* strcpy(char* dest, const char* src);
; RCX = dest, RDX = src
; -----------------------------------------------------------------------------
; @brief 拷贝字符串（含结尾 '\0'，等价于 C 标准库 strcpy）。
; @param RCX dest —— 目标缓冲区。
; @param RDX src  —— 源字符串。
; @return RAX —— 返回 dest 首地址。
;
; @details
; 逐字节拷贝，直到把 '\0' 也复制过去为止（判断发生在写之后，所以结尾符一定被复制）：
; - `mov r9, rcx` 暂存 dest 首地址：循环会不断递增 RDI，返回时已经无法找回起点；
; - 使用两个数据移动而不是串操作指令，原因同上：内核里的字符串普遍很短，
;   手写循环的常数开销更低。
;
; @warning **不做任何边界检查**，是内核里最危险的函数之一（经典栈溢出源头）。
;          拷贝外部可控字符串时请改用带长度上限的实现（strncpy/自研 strcpy_s），
;          或先用 strlen 校验长度。
PUBLIC strcpy
strcpy PROC
    push rsi
    push rdi
    mov rdi, rcx      ; rdi = dest
    mov rsi, rdx      ; rsi = src
    mov r9, rcx       ; 暂存 dest 起始地址以便返回

_strcpy_loop:
    mov al, byte ptr [rsi]    ; 读取 src 字符
    mov byte ptr [rdi], al    ; 写入 dest
    test al, al               ; 是否拷贝到了 '\0'？
    jz _strcpy_done           ; 如果是，结束拷贝
    inc rdi                   ; dest++
    inc rsi                   ; src++
    jmp _strcpy_loop

_strcpy_done:
    mov rax, r9               ; 返回 dest 起始地址
    pop rdi
    pop rsi
    ret
strcpy ENDP

; -----------------------------------------------------------------------------
; char* strncpy(char* dest, const char* src, size_t n);
; RCX = dest, RDX = src, R8 = n
; -----------------------------------------------------------------------------
; @brief 最多拷贝 n 个字符，源串不足 n 时用 '\0' 补齐（等价于 C 标准库 strncpy）。
; @param RCX dest —— 目标缓冲区，**必须至少有 n 个字节的可写空间**。
; @param RDX src  —— 源字符串（必须以 '\0' 结尾）。
; @param R8  n    —— 最多写入 dest 的字节数。
; @return RAX —— 返回 dest 首地址。
;
; @details
; 标准语义分两段，实现必须严格照做，否则与 MSVC/glibc 行为不一致：
; 1) **拷贝段**：逐字节从 src 复制到 dest，遇到 src 的 '\0' 时**先把 '\0' 写进去**
;    再停止（与 strcpy 相同：判断发生在写之后）；
; 2) **填充段**：若 src 提前结束（此时 R8 还剩下 n - strlen(src) - 1 次），
;    必须继续向 dest 写入 '\0'，直到**总共写满 n 个字节**。
;    这一步常被漏掉：标准 C 要求 dest 在 n 范围内被完全覆盖，
;    调用方（例如把结构体清零后填定长字段）依赖这一点；
; 3) 若 src 长度 >= n，则拷贝段在写满 n 个字节后结束，**不写结尾 '\0'**，
;    结果是一个“非 NUL 结尾”的定长字段——这是标准的既定行为，调用方需自行补 '\0'。
;
; 实现上用一个计数器 R10 从 n 递减，每次写入后 `dec r10`：
; 拷贝路径上 r10 归零即说明 n 已用尽；填充路径上 r10 归零即说明补满。
; `test r8, r8 / jz` 先处理 n==0：按标准必须**连一次写都不做**（dest 可能无效）。
;
; @warning n 是“写给 dest 的字节数上限”，而不是“src 的读取上限”：
;          源串若没有 '\0'，本函数会一直读到 '\0' 为止（与标准一致），
;          因此 src 仍是外部可控数据时必须先校验其长度。
; @warning 本函数**不做任何重叠检查**，src 与 dest 重叠时行为未定义。
PUBLIC strncpy
strncpy PROC
    push rsi
    push rdi
    mov rdi, rcx              ; rdi = dest
    mov rsi, rdx              ; rsi = src
    mov r9, rcx               ; 暂存 dest 起始地址以便返回
    mov r10, r8               ; r10 = 剩余可写字节数

    test r10, r10
    jz _strncpy_done          ; n == 0：一个字节都不写

_strncpy_copy_loop:
    mov al, byte ptr [rsi]    ; 读取 src 字符
    mov byte ptr [rdi], al    ; 写入 dest
    inc rdi                   ; dest++
    dec r10                   ; 已用掉一个可写字节
    jz _strncpy_done          ; n 已用尽：拷贝结束（此时不保证有 '\0'）
    test al, al               ; 拷贝到了 '\0' 吗？
    jz _strncpy_pad           ; 是：src 结束，剩余空间必须用 '\0' 填满
    inc rsi                   ; src++
    jmp _strncpy_copy_loop

_strncpy_pad:
    xor al, al                ; al = '\0'
    mov rcx, r10              ; rcx = 还需要补的字节数
    rep stosb                 ; 用 '\0' 填满剩余部分

_strncpy_done:
    mov rax, r9               ; 返回 dest 起始地址
    pop rdi
    pop rsi
    ret
strncpy ENDP

; -----------------------------------------------------------------------------
; char* strstr(const char* str, const char* substr);
; RCX = str, RDX = substr
; -----------------------------------------------------------------------------
; @brief 在字符串中查找子串（等价于 C 标准库 strstr）。
; @param RCX str    —— 被搜索的主字符串。
; @param RDX substr —— 要查找的子串。
; @return RAX —— 首次出现位置的指针；未找到返回 NULL(0)。
;
; @details
; 经典的双层循环（朴素子串匹配，最坏 O(n*m)，但对内核里几十字节的字符串完全够用，
; 且代码体积极小；KMP/Boyer-Moore 需要额外空间和预处理，得不偿失）。
; - 先处理 `substr == ""` 的特例：按 C 标准必须返回 str 本身（很多实现漏掉，
;   会导致调用方拿到 NULL 并崩溃）；
; - 外层循环 rdi 逐个试起点：读 str 当前字符，遇到 '\0' 说明整串扫完仍未匹配；
; - 首字符命中后用 RSI 指向 substr、RBX 指向 str 的当前匹配游标，进入内层循环
;   逐字符确认；内层用 `test r9b, r9b` 判断“substr 已经走到 '\0'”——
;   这意味着整段子串都匹配成功，返回**外层循环里保存的起点 rdi**（注意不是 RBX，
;   RBX 在内层已经前进了）；
; - 内层失败则回到 `_strstr_next_char`，只把 rdi 前进一格重新尝试。
;
; @note RBX 是非易失寄存器，因此本函数是唯一需要 push rbx 的函数；
;       r8/r9/r10 是易失寄存器，可自由使用。
PUBLIC strstr
strstr PROC
    push rsi
    push rdi
    push rbx

    ; 检查 substr 是否为空字符串
    movzx eax, byte ptr [rdx] 
    test al, al
    jnz _strstr_start
    mov rax, rcx              ; 如果 substr 为空，直接返回 str 起始地址
    jmp _strstr_exit

_strstr_start:
    mov rdi, rcx              ; rdi = 遍历 str 的当前指针

_strstr_outer_loop:
    movzx r8d, byte ptr [rdi] ; r8b = 当前 str 的字符
    test r8b, r8b
    jz _strstr_not_found      ; 如果 str 到达 '\0'，说明没找到，跳出

    cmp r8b, al               ; 和 substr 的首字符比对
    jne _strstr_next_char     ; 如果不同，跳到下一个字符

    ; 首字符匹配成功，开始内层循环比对剩余字符
    mov rsi, rdx              ; rsi = substr 的基址
    mov rbx, rdi              ; rbx = str 中匹配的起始游标

_strstr_inner_loop:
    inc rsi                   ; substr++
    movzx r9d, byte ptr [rsi]
    test r9b, r9b             ; substr 到达 '\0' 了吗？
    jz _strstr_found          ; 如果到了，说明完整匹配成功！

    inc rbx                   ; str 游标++
    movzx r10d, byte ptr [rbx]
    cmp r10b, r9b             ; 继续比对后续字符
    je _strstr_inner_loop     ; 如果相等，继续内层循环

    ; 内层循环匹配失败，回到外层循环继续找下一个可能的首字符
_strstr_next_char:
    inc rdi                   ; str 游标++
    jmp _strstr_outer_loop

_strstr_found:
    mov rax, rdi              ; 找到了！返回匹配起点的指针
    jmp _strstr_exit

_strstr_not_found:
    xor rax, rax              ; 没找到，返回 NULL (0)

_strstr_exit:
    pop rbx
    pop rdi
    pop rsi
    ret
strstr ENDP


; -----------------------------------------------------------------------------
; char* strchr(const char* s, int c);
; RCX = str, RDX = c
; -----------------------------------------------------------------------------
; @brief 在字符串中查找指定字符（等价于 C 标准库 strchr）。
; @param RCX s —— 字符串。
; @param RDX c —— 要查找的字符（低 8 位有效）。
; @return RAX —— 首次出现位置的指针；未找到返回 NULL(0)。
;
; @details
; 循环中**先比较、后判结尾**，这个顺序是有意为之：
; 当调用 `strchr(s, '\0')` 时，标准要求返回指向结尾 '\0' 的指针（而不是 NULL），
; 因此必须允许“在结尾符处匹配成功”。若把 `test eax, eax` 放在 `cmp` 之前，
; 就永远找不到结尾符，这类 Bug 在解析器代码里非常隐蔽。
;
; @note `cmp eax, edx` 比较的是 32 位：EAX 已经被 `movzx` 零扩展为 0..255，
;       而 EDX 里是调用方传入的 int（可能带高位）。标准 C 会先把 c 转成 char，
;       本实现要求调用方传入的值位于 0..255（正常调用都满足这一点）。
PUBLIC strchr
strchr PROC
    push rdi
    mov rdi, rcx              ; rdi = s (字符串指针)
_strchr_loop:
    movzx eax, byte ptr [rdi] ; 读取当前字符
    cmp eax, edx              ; 与目标字符 c 比较
    je _strchr_found          ; 如果相等，找到了，跳转
    test eax, eax             ; 检查是否到了字符串末尾 '\0'
    jz _strchr_not_found      ; 如果到了末尾还没找到，跳转
    inc rdi                   ; 指针后移
    jmp _strchr_loop          ; 继续循环
_strchr_found:
    mov rax, rdi              ; 返回找到的地址
    jmp _strchr_done
_strchr_not_found:
    xor rax, rax              ; 没找到，返回 NULL (0)
_strchr_done:
    pop rdi
    ret
strchr ENDP

; -----------------------------------------------------------------------------
; void __chkstk();
; MSVC 隐式依赖，用于探测大于 4KB 的局部变量栈分配
; -----------------------------------------------------------------------------
; @brief 栈探测（stack probe）：MSVC 隐式依赖的编译器辅助函数。
;
; @details
; 【谁会产生对它的调用】
; 当某个函数在栈上分配的局部变量超过 4KB（即一个页）时，MSVC 不会直接
; `sub rsp, size`，而是先调用 `__chkstk`，由它逐页“触摸”即将使用的栈空间。
; 原因：Windows/UEFI 的栈增长依赖**保护页(guard page)** 机制，如果一次性把
; RSP 跨过多个页，写入时可能跳过保护页，导致栈扩容失败、直接访问无效内存。
; 逐页触摸可以保证每一步都命中保护页，让内核/操作系统有机会扩展栈。
;
; 【寄存器约定】
; - 入口：**RAX = 要分配的字节数**（不是由 RCX 传参，这是 MSVC 内部约定）；
; - 返回：不改变 RSP、不改变 RAX 语义（保持原值），仅完成探测。
;
; 【实现要点】
; - 先 `push rcx / push rax`：RCX 和 RAX 在真实 CRT 的实现里属于“可被破坏”，
;   但本实现选择保存它们，避免与老代码里“依赖寄存器被保留”的假设冲突；
;   同时这两个 push（共 16 字节 = 0x10）也是第 327 行 `add rcx, 10h` 的由来——
;   减去这两个 push，才能还原到调用瞬间的 RSP；
; - `cmp rax, 1000h / jb _chkstk_end`：不足一页（4KB）时无需探测，直接返回
;   （此时无论如何都不会跨页）；
; - 循环体：`sub rcx, 1000h` 把探针往下挪一页，`test dword ptr [rcx], eax`
;   **只读一个双字但不改变内存**（test 只影响标志位），作用是“让这一页被真正访问到”；
;   `sub rax, 1000h` 递减剩余量，`cmp rax, 1000h / ja` 直到不足一页为止。
;
; @warning 如果目标平台没有保护页机制（某些极简裸机启动阶段），此函数仍然安全，
;          只是探测动作是多余的；反之如果在“栈尚未建立”时被调用，任何探测都可能
;          触发异常，因此请确保进入 C/C++ 代码前已完成栈初始化。
; @note 必须导出为 `__chkstk`（不要加下划线前缀），这是 MSVC 目标文件里的原始符号名。
PUBLIC __chkstk
__chkstk PROC
    push rcx
    push rax
    
    cmp rax, 1000h         
    jb _chkstk_end
    
    mov rcx, rsp           
    add rcx, 10h           
    
_chkstk_loop:
    sub rcx, 1000h         
    test dword ptr [rcx], eax 
    sub rax, 1000h
    cmp rax, 1000h
    ja _chkstk_loop        

_chkstk_end:
    pop rax
    pop rcx
    ret
__chkstk ENDP

end