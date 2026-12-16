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
available. The window can move to the next free space if the original goal
is in a fully occupied region. Implement the placement algorithm and return
the index (0 through 63) of one set bit. Use the original goal and the available runs
to choose placement near the file and limit fragmentation. Include all C
helpers in policy.c. The host invokes the function on a synthetic fragmented
bitmap before enabling it and on real bitmap snapshots afterward.

Scan the 64-bit window at most once. Use freestanding C99
without headers, preprocessor directives, inline assembly, imports, or system
calls. The host compiles it as WebAssembly. The allocator owns the live
bitmap, block accounting, and extent updates. Return JSON only.
