# e2fsprogs Page Cache Allocation Agent

Return a single JSON object {"files":{"policy.c":"complete freestanding C
source"}}. The startup input lists only the live filesystem block size and
capacity. Write a policy that predicts short-term demand at each new allocation
from the current write, nearby free blocks, and completed write history.

Implement this function:

int plan_block(unsigned long long start, unsigned long long goal,
               unsigned long long free_mask, unsigned long long adjacent,
               unsigned long long remaining, unsigned long long recent);

Bit i of free_mask means physical block start + i is free. The mask is nonzero.
Goal is the default allocator's free block. Adjacent marks candidate blocks that
would extend a mapped logical neighbor of this file. Intersect it with
free_mask. Remaining counts blocks through the end of the current write,
including this block, and can include already mapped blocks. Recent is the
rounded moving average of newly allocated blocks per past allocating write,
or zero when no history is available. Both counts are bounded by 64.

Predict a near-term run length in 1 through 64 and return
64 * prediction + offset, where offset indexes a set bit of free_mask.
Use the current write length as the primary signal. Recent allocating writes
can guide a modest extension when the current request already has an adjacent
mapping. Favor extending a usable neighbor. For a new run, select the smallest
free run that can serve the prediction so short writes preserve longer runs.
If no run fits, choose the longest available run. Break ties with proximity
to goal. The allocator calls again for subsequent blocks, so preserve an
adjacent forward run when it can serve the remaining current write.

Use only the supplied observations. Benchmark names, files, parameters, phase
definitions, lifetime labels, future operations, and Oracle information are
outside the policy's inputs. The allocator keeps the bitmap, validates the
selected bit, and performs the allocation. Keep work bounded by 64 bits
under the filesystem lock. Use freestanding C99 without headers, preprocessor
directives, inline assembly, imports, system calls, or persistent state.
Keep shifts in 0 through 63 and call bit-count builtins only on nonzero
operands when required. The host compiles the response as WebAssembly.
