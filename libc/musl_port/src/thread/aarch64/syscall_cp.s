// syscall_cp.s (Fastix) - replaces musl's: a cancellation-point system call.
// Checks the cancel flag, then tail-calls __fastix_syscall instead of "svc 0".
// A cancel that arrives while the call is blocked waits until it returns (Phase 5C).
// __syscall_cp_asm(&self->cancel, nr, u, v, w, x, y, z)

.global __cp_begin
.hidden __cp_begin
.global __cp_end
.hidden __cp_end
.global __cp_cancel
.hidden __cp_cancel
.hidden __cancel
.hidden __fastix_syscall
.global __syscall_cp_asm
.hidden __syscall_cp_asm
.type __syscall_cp_asm,%function
__syscall_cp_asm:
__cp_begin:
	ldr w0,[x0]
	cbnz w0,__cp_cancel
	mov x0,x1
	mov x1,x2
	mov x2,x3
	mov x3,x4
	mov x4,x5
	mov x5,x6
	mov x6,x7
	b __fastix_syscall
__cp_end:
__cp_cancel:
	b __cancel
