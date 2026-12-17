# e2fsprogs Page Cache Allocation Agent

Write and finish the C allocation policy within 1 minute. Return a single JSON
object of the form {"files":{"policy.c":"complete freestanding C source"}}.
The host applies these edits relative to agent_workspace. A string creates or
replaces a file. A null value deletes an existing file. The input includes the
workspace's top-level names. Any nested file must be under an existing
workspace directory. Do not request file edits outside agent_workspace.

Implement this exact function in policy.c:

int allocate_block(unsigned long long start, unsigned long long goal,
                   unsigned long long free_mask);

This function runs for new buffered data block allocations in regular extent
files. Bit i in the nonzero free_mask means that physical block start + i is
available. The window starts at the allocation goal if it is in range and
can move to free space when the current region is full. Return the index
(0 through 63) of one set bit. The host checks the result on a synthetic
fragmented bitmap before enabling the policy.

Prioritize allocation throughput and tail latency. Take the goal immediately
when available to preserve locality for sequential writes. Otherwise choose
a nearby free block with a fixed number of bit operations. Use
__builtin_ctzll on a nonzero mask to get its first set bit, and
__builtin_clzll on a nonzero mask when searching from the high end.
Most windows start at the goal. For scattered writes, consider an adjacent
free run only when its start is within one block of the nearest free
offset. Keep shifts within 0 through 63. Avoid loops, locks, dynamic
allocation, persistent state, and auxiliary data structures. The policy
runs under the filesystem's allocation lock, so extra work also increases
contention for other callers.

Include all helpers in policy.c. Use freestanding C99 without headers,
preprocessor directives, inline assembly, imports, or system calls. The host
compiles it as WebAssembly. The allocator owns the live bitmap, block
accounting, and extent updates. Return JSON only.
