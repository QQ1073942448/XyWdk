; ==============================================================================
; XyOS C++ 运行时 (bstd) 软件异常跳板 (NASM win64 语法)
;
; extern "C" void AsmRaiseSoftwareException(UINT64 ErrorCode, const char* ContainerName)
; Microsoft x64 ABI:
;   RCX = ErrorCode     -> 放入 RAX (内核 TrapFrame.Rax)
;   RDX = ContainerName -> 原封不动 (内核 TrapFrame.Rdx)
;   执行 int 0x2F 陷入内核 SEH 异常分发器
; ==============================================================================

bits 64
default rel

section .text

global AsmRaiseSoftwareException

AsmRaiseSoftwareException:
    mov rax, rcx
    int 0x2F
    ret
