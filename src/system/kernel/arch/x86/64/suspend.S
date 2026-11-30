/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 *
 * The real mode part follows the boot loader's long_smp_trampoline.S
 * (Copyright 2001, Travis Geiselbrecht; 2012, Alex Smith; NewOS License).
 */


/*!	Suspend to RAM (ACPI S3): saving the boot CPU's state, and the code the
	firmware jumps to when the system wakes up.

	x86_64_suspend_save() works like setjmp(): it saves the callee-saved
	registers and the CPU's system state into a struct
	x86_64_suspend_context and returns 0. When the system wakes up, the
	firmware starts the CPU in real mode at the ACPI waking vector, which
	points at a copy of x86_64_wakeup_trampoline below 1 MB. The trampoline
	switches to long mode with temporary page tables that map itself and the
	kernel, and jumps to x86_64_suspend_resume(), which restores the saved
	state and returns 1 from x86_64_suspend_save().
*/


#include <asm_defs.h>

#include <arch/x86/descriptors.h>


#define MSR_EFER			0xc0000080
#define MSR_FS_BASE			0xc0000100
#define MSR_GS_BASE			0xc0000101
#define MSR_KERNEL_GS_BASE	0xc0000102

// struct x86_64_suspend_context (arch_suspend.cpp)
#define CTX_RBX				0
#define CTX_RBP				8
#define CTX_R12				16
#define CTX_R13				24
#define CTX_R14				32
#define CTX_R15				40
#define CTX_RSP				48
#define CTX_RIP				56
#define CTX_RFLAGS			64
#define CTX_CR0				72
#define CTX_CR3				80
#define CTX_CR4				88
#define CTX_EFER			96
#define CTX_FS_BASE			104
#define CTX_GS_BASE			112
#define CTX_KERNEL_GS_BASE	120
#define CTX_GDTR			128
#define CTX_IDTR			144
#define CTX_TR				160


.text

/* int x86_64_suspend_save(struct x86_64_suspend_context* context) */
FUNCTION(x86_64_suspend_save):
	movq	%rbx, CTX_RBX(%rdi)
	movq	%rbp, CTX_RBP(%rdi)
	movq	%r12, CTX_R12(%rdi)
	movq	%r13, CTX_R13(%rdi)
	movq	%r14, CTX_R14(%rdi)
	movq	%r15, CTX_R15(%rdi)

	// The stack pointer and address as after our return.
	leaq	8(%rsp), %rax
	movq	%rax, CTX_RSP(%rdi)
	movq	(%rsp), %rax
	movq	%rax, CTX_RIP(%rdi)

	pushfq
	popq	CTX_RFLAGS(%rdi)

	movq	%cr0, %rax
	movq	%rax, CTX_CR0(%rdi)
	movq	%cr3, %rax
	movq	%rax, CTX_CR3(%rdi)
	movq	%cr4, %rax
	movq	%rax, CTX_CR4(%rdi)

	movq	%rdi, %rsi
	movl	$MSR_EFER, %ecx
	rdmsr
	movl	%eax, CTX_EFER(%rsi)
	movl	%edx, CTX_EFER + 4(%rsi)
	movl	$MSR_FS_BASE, %ecx
	rdmsr
	movl	%eax, CTX_FS_BASE(%rsi)
	movl	%edx, CTX_FS_BASE + 4(%rsi)
	movl	$MSR_GS_BASE, %ecx
	rdmsr
	movl	%eax, CTX_GS_BASE(%rsi)
	movl	%edx, CTX_GS_BASE + 4(%rsi)
	movl	$MSR_KERNEL_GS_BASE, %ecx
	rdmsr
	movl	%eax, CTX_KERNEL_GS_BASE(%rsi)
	movl	%edx, CTX_KERNEL_GS_BASE + 4(%rsi)

	sgdt	CTX_GDTR(%rsi)
	sidt	CTX_IDTR(%rsi)
	str		CTX_TR(%rsi)

	xorl	%eax, %eax
	ret
FUNCTION_END(x86_64_suspend_save)


/*	Entered from the trampoline in long mode on its temporary page tables,
	with interrupts disabled, no usable stack and %rdi pointing at the
	context. */
FUNCTION(x86_64_suspend_resume):
	movq	%rdi, %rsi

	// EFER first: the trampoline only set LME and NXE.
	movl	$MSR_EFER, %ecx
	movl	CTX_EFER(%rsi), %eax
	movl	CTX_EFER + 4(%rsi), %edx
	wrmsr

	movq	CTX_CR4(%rsi), %rax
	movq	%rax, %cr4
	movq	CTX_CR3(%rsi), %rax
	movq	%rax, %cr3
	movq	CTX_CR0(%rsi), %rax
	movq	%rax, %cr0

	lgdt	CTX_GDTR(%rsi)
	lidt	CTX_IDTR(%rsi)

	movq	CTX_RSP(%rsi), %rsp

	pushq	$KERNEL_CODE_SELECTOR
	leaq	1f(%rip), %rax
	pushq	%rax
	lretq
1:
	movl	$KERNEL_DATA_SELECTOR, %eax
	movw	%ax, %ss
	xorl	%eax, %eax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %fs
	movw	%ax, %gs

	// The TSS descriptor is still marked busy from before the sleep, and
	// LTR faults on a busy one.
	movzwl	CTX_TR(%rsi), %eax
	movq	CTX_GDTR + 2(%rsi), %rdx
	andb	$0xfd, 5(%rdx, %rax)
	ltr		%ax

	// Loading the segment registers cleared their bases.
	movl	$MSR_FS_BASE, %ecx
	movl	CTX_FS_BASE(%rsi), %eax
	movl	CTX_FS_BASE + 4(%rsi), %edx
	wrmsr
	movl	$MSR_GS_BASE, %ecx
	movl	CTX_GS_BASE(%rsi), %eax
	movl	CTX_GS_BASE + 4(%rsi), %edx
	wrmsr
	movl	$MSR_KERNEL_GS_BASE, %ecx
	movl	CTX_KERNEL_GS_BASE(%rsi), %eax
	movl	CTX_KERNEL_GS_BASE + 4(%rsi), %edx
	wrmsr

	movq	CTX_RBX(%rsi), %rbx
	movq	CTX_RBP(%rsi), %rbp
	movq	CTX_R12(%rsi), %r12
	movq	CTX_R13(%rsi), %r13
	movq	CTX_R14(%rsi), %r14
	movq	CTX_R15(%rsi), %r15

	pushq	CTX_RFLAGS(%rsi)
	popfq

	// Return 1 from x86_64_suspend_save().
	movq	CTX_RIP(%rsi), %rcx
	movl	$1, %eax
	jmp		*%rcx
FUNCTION_END(x86_64_suspend_resume)


/*	Copied below 1 MB, to a page aligned address. The firmware enters it in
	real mode with %cs:%ip = (address >> 4):0. arch_suspend.cpp fills in the
	data at the end: the temporary page tables in x86_64_wakeup_cr3, the
	CR4 and EFER bits they need, the context and x86_64_suspend_resume. */
.code16
FUNCTION(x86_64_wakeup_trampoline):
	cli
	cld
	movw	%cs, %ax
	movw	%ax, %ds
	movw	%ax, %ss
	movzwl	%ax, %ebx
	shll	$4, %ebx
		// %ebx: the trampoline's physical address

	// Point the GDT pointer and the far jumps at where we are.
	leal	(.Lgdt - x86_64_wakeup_trampoline)(%ebx), %eax
	movl	%eax, (.Lgdtr - x86_64_wakeup_trampoline + 2)
	leal	(.Lprotected - x86_64_wakeup_trampoline)(%ebx), %eax
	movl	%eax, (.Lfar32 - x86_64_wakeup_trampoline)
	leal	(.Llong - x86_64_wakeup_trampoline)(%ebx), %eax
	movl	%eax, (.Lfar64 - x86_64_wakeup_trampoline)

	lgdtl	(.Lgdtr - x86_64_wakeup_trampoline)

	movl	%cr0, %eax
	orl		$1, %eax
	movl	%eax, %cr0
	ljmpl	*(.Lfar32 - x86_64_wakeup_trampoline)

.code32
.Lprotected:
	movl	$0x10, %eax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %fs
	movw	%ax, %gs
	movw	%ax, %ss

	// PAE (and LA57 if the kernel uses 5-level paging), the temporary page
	// tables, then long mode.
	movl	(.Lcr4 - x86_64_wakeup_trampoline)(%ebx), %eax
	movl	%eax, %cr4
	movl	(.Lcr3 - x86_64_wakeup_trampoline)(%ebx), %eax
	movl	%eax, %cr3
	movl	$MSR_EFER, %ecx
	rdmsr
	orl		(.Lefer - x86_64_wakeup_trampoline)(%ebx), %eax
	wrmsr

	movl	%cr0, %eax
	orl		$0x80000001, %eax
	movl	%eax, %cr0
	ljmpl	*(.Lfar64 - x86_64_wakeup_trampoline)(%ebx)

.code64
.Llong:
	movl	%ebx, %ebx
	movq	(.Lcontext - x86_64_wakeup_trampoline)(%rbx), %rdi
	movq	(.Lentry - x86_64_wakeup_trampoline)(%rbx), %rax
	jmp		*%rax

.align 16
.Lgdt:
	.quad	0
	.quad	0x00cf9a000000ffff	// 0x08: 32-bit code
	.quad	0x00cf92000000ffff	// 0x10: data
	.quad	0x00af9a000000ffff	// 0x18: 64-bit code
.Lgdtr:
	.word	.Lgdtr - .Lgdt - 1
	.long	0
.Lfar32:
	.long	0
	.word	0x08
.Lfar64:
	.long	0
	.word	0x18

.align 8
.globl x86_64_wakeup_cr3
x86_64_wakeup_cr3:
.Lcr3:
	.long	0
.globl x86_64_wakeup_cr4
x86_64_wakeup_cr4:
.Lcr4:
	.long	0
.globl x86_64_wakeup_efer
x86_64_wakeup_efer:
.Lefer:
	.long	0
	.long	0
.globl x86_64_wakeup_context
x86_64_wakeup_context:
.Lcontext:
	.quad	0
.globl x86_64_wakeup_entry
x86_64_wakeup_entry:
.Lentry:
	.quad	0
.globl x86_64_wakeup_trampoline_end
x86_64_wakeup_trampoline_end:
