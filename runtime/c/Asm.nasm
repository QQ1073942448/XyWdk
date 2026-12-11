; ==============================================================================
; XyCRT 纯裸机 x64 底层内存与字符串例程 (NASM win64 语法)
;
; 由原 MASM Asm.asm 逐指令翻译，严格遵守 Microsoft x64 调用约定:
;   - 参数顺序: RCX, RDX, R8, R9
;   - 返回值:   RAX
;   - 非易失寄存器: RBX, RBP, RDI, RSI, R12-R15 (全部成对 push/pop 保存)
;   - 方向标志 DF: 入口为 0，出口必须为 0
;   - 包含 12 个 CRT 核心符号 + MinGW-w64 兼容别名 ___chkstk_ms
; ==============================================================================

bits 64
default rel

section .text

global memset
global memcpy
global memmove
global memcmp
global strlen
global strcmp
global strncmp
global strcpy
global strncpy
global strstr
global strchr
global __chkstk
global ___chkstk_ms

; void* memset(void* dst, int c, size_t n)
memset:
    push rdi
    mov rdi, rcx
    mov al, dl
    mov rcx, r8
    mov r9, rdi
    rep stosb
    mov rax, r9
    pop rdi
    ret

; void* memcpy(void* dst, const void* src, size_t n)
memcpy:
    push rdi
    push rsi
    mov rdi, rcx
    mov rsi, rdx
    mov rcx, r8
    mov r9, rdi
    rep movsb
    mov rax, r9
    pop rsi
    pop rdi
    ret

; void* memmove(void* dst, const void* src, size_t n)
memmove:
    push rdi
    push rsi
    mov rdi, rcx
    mov rsi, rdx
    mov rcx, r8
    mov r9, rdi
    test rcx, rcx
    jz .done
    cmp rdi, rsi
    je .done
    jb .fwd
    mov rax, rsi
    add rax, rcx
    cmp rdi, rax
    jae .fwd
    add rdi, rcx
    dec rdi
    add rsi, rcx
    dec rsi
    std
    rep movsb
    cld
    jmp .done
.fwd:
    cld
    rep movsb
.done:
    mov rax, r9
    pop rsi
    pop rdi
    ret

; int memcmp(const void* s1, const void* s2, size_t n)
memcmp:
    push rdi
    push rsi
    mov rdi, rcx
    mov rsi, rdx
    mov rcx, r8
    xor rax, rax
    test rcx, rcx
    jz .done
    repe cmpsb
    je .done
    movzx eax, byte [rdi - 1]
    movzx ecx, byte [rsi - 1]
    sub eax, ecx
.done:
    pop rsi
    pop rdi
    ret

; size_t strlen(const char* s)
strlen:
    push rdi
    mov rdi, rcx
    mov rcx, -1
    xor al, al
    repne scasb
    mov rax, -2
    sub rax, rcx
    pop rdi
    ret

; int strcmp(const char* s1, const char* s2)
strcmp:
    push rsi
    push rdi
    mov rdi, rcx
    mov rsi, rdx
.loop:
    movzx eax, byte [rdi]
    movzx ecx, byte [rsi]
    test al, al
    jz .done
    cmp al, cl
    jne .done
    inc rdi
    inc rsi
    jmp .loop
.done:
    sub eax, ecx
    pop rdi
    pop rsi
    ret

; int strncmp(const char* s1, const char* s2, size_t n)
strncmp:
    push rsi
    push rdi
    mov rdi, rcx
    mov rsi, rdx
    test r8, r8
    jz .equal
.loop:
    movzx eax, byte [rdi]
    movzx ecx, byte [rsi]
    cmp al, cl
    jne .done
    test al, al
    jz .done
    inc rdi
    inc rsi
    dec r8
    jnz .loop
.equal:
    xor eax, eax
    xor ecx, ecx
.done:
    sub eax, ecx
    pop rdi
    pop rsi
    ret

; char* strcpy(char* dest, const char* src)
strcpy:
    push rsi
    push rdi
    mov rdi, rcx
    mov rsi, rdx
    mov r9, rcx
.loop:
    mov al, byte [rsi]
    mov byte [rdi], al
    test al, al
    jz .done
    inc rdi
    inc rsi
    jmp .loop
.done:
    mov rax, r9
    pop rdi
    pop rsi
    ret

; char* strncpy(char* dest, const char* src, size_t n)
strncpy:
    push rsi
    push rdi
    mov rdi, rcx
    mov rsi, rdx
    mov r9, rcx
    mov r10, r8
    test r10, r10
    jz .done
.copy_loop:
    mov al, byte [rsi]
    mov byte [rdi], al
    inc rdi
    dec r10
    jz .done
    test al, al
    jz .pad
    inc rsi
    jmp .copy_loop
.pad:
    xor al, al
    mov rcx, r10
    rep stosb
.done:
    mov rax, r9
    pop rdi
    pop rsi
    ret

; const char* strstr(const char* str, const char* substr)
strstr:
    push rsi
    push rdi
    push rbx
    movzx eax, byte [rdx]
    test al, al
    jnz .start
    mov rax, rcx
    jmp .exit
.start:
    mov rdi, rcx
.outer_loop:
    movzx r8d, byte [rdi]
    test r8b, r8b
    jz .not_found
    cmp r8b, al
    jne .next_char
    mov rsi, rdx
    mov rbx, rdi
.inner_loop:
    inc rsi
    movzx r9d, byte [rsi]
    test r9b, r9b
    jz .found
    inc rbx
    movzx r10d, byte [rbx]
    cmp r10b, r9b
    je .inner_loop
.next_char:
    inc rdi
    jmp .outer_loop
.found:
    mov rax, rdi
    jmp .exit
.not_found:
    xor rax, rax
.exit:
    pop rbx
    pop rdi
    pop rsi
    ret

; const char* strchr(const char* s, int c)
strchr:
    push rdi
    mov rdi, rcx
.loop:
    movzx eax, byte [rdi]
    cmp eax, edx
    je .found
    test eax, eax
    jz .not_found
    inc rdi
    jmp .loop
.found:
    mov rax, rdi
    jmp .done
.not_found:
    xor rax, rax
.done:
    pop rdi
    ret

; void __chkstk(void) / ___chkstk_ms(void)
; 栈探测例程: RAX = 本次需要向下扩展的栈字节数，所有通用寄存器均保持不变
___chkstk_ms:
__chkstk:
    push rcx
    push rax
    cmp rax, 0x1000
    jb .end
    mov rcx, rsp
    add rcx, 0x10
.loop:
    sub rcx, 0x1000
    test dword [rcx], eax
    sub rax, 0x1000
    cmp rax, 0x1000
    ja .loop
.end:
    pop rax
    pop rcx
    ret
