// The heap's arena, for heap_rp2.cpp, which takes the span between the linker's
// `end` and `__StackLimit` as a board's does. Defined here as one block with a
// symbol at each end, which a C++ definition cannot give. SIM_HEAP_BYTES comes
// from build_shell_sim.sh: about what a Pico 2 W has free for its heap.
#ifndef SIM_HEAP_BYTES
#define SIM_HEAP_BYTES 430080
#endif
	.section	.bss.rpc_sim_heap,"",@
	.globl	end
	.p2align	4
end:
	.skip	SIM_HEAP_BYTES
	.size	end, SIM_HEAP_BYTES
	.globl	__StackLimit
__StackLimit:
	.skip	16
	.size	__StackLimit, 16
