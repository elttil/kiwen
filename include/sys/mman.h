// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef SYS_MMAN_H
#define SYS_MMAN_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <stddef.h>
#include <typedefs.h>

#define MAP_FAILED ((void *)-1)

// Refused by mmap: a mapping is at least readable.
#define PROT_NONE 0
#define PROT_READ (1 << 0)
#define PROT_WRITE (1 << 1)
#define PROT_EXEC (1 << 2)

#define MAP_PRIVATE (1 << 0)
#define MAP_ANONYMOUS (1 << 1)
#define MAP_SHARED (1 << 2)
#define MAP_STACK (1 << 3)
// Anonymous mappings only. Lands at addr or fails; never replaces a mapping.
#define MAP_FIXED (1 << 4)
// [MAP_FIXED_FLOOR, MAP_FIXED_LIMIT) is where a MAP_FIXED mapping may land.
#define MAP_FIXED_FLOOR 0x10000ULL
#define MAP_FIXED_LIMIT 0xF000000000ULL

#ifndef KERNEL
// What sa_default_allocator() answers in a process holding no allocator:
// no od has this number, so every call naming it is refused.
#define SA_NO_ALLOCATOR ((int)-1)

// Charges the mapping's address space to `allocator`, an allocator
// capability, and fails if that would exceed its limit.
err_t sa_mmap_from(int allocator, void *addr, size_t length, int prot,
                   int flags, int od, size_t offset, void **out);
// Charges whatever allocator libc holds by default, which is none until
// it resolves /mem/self. A process needing a specific one - a driver with
// a reserved allocator for its DMA ring and an ordinary one for its heap -
// uses sa_mmap_from() for that mapping.
err_t sa_mmap(void *addr, size_t length, int prot, int flags, int od,
              size_t offset, void **out);
void *mmap(void *addr, size_t length, int prot, int flags, int fd,
           size_t offset);
// Sets the allocator sa_mmap() charges by default from "/mem/self" in the
// current mount table, to SA_NO_ALLOCATOR if the table does not name one.
// Authoritative, not additive: a namespace that drops the name drops the
// charge, rather than leaving libc pointing at an od that namespace closed.
// Every door into a new namespace goes through this: exec, and
// sandbox_enter().
void sa_adopt_default_allocator(void);
// What sa_mmap() and the exec wrappers charge against when no allocator is
// named explicitly.
int sa_default_allocator(void);
// Mints an allocator derived from `parent`. Limits never widen, so this
// needs no privilege of its own - see SYS_ALLOC_MINT in syscalls.h.
err_t sa_alloc_mint(int parent, u64 tier, u64 virtual_limit, u64 resident_limit,
                    int *out_od);
// Narrows `allocator` in place - see SYS_ALLOC_REDUCE in syscalls.h.
// ALLOC_NO_LIMIT keeps a limit as it is.
err_t sa_alloc_reduce(int allocator, u64 virtual_limit, u64 resident_limit);
err_t sa_munmap(void *addr, size_t length);
err_t sa_mprotect(void *addr, size_t length, int prot);
int mprotect(void *addr, size_t length, int prot);
// Unmaps every mapping except those containing one of `keep`'s addresses.
// Nothing is unmapped unless each address is inside a mapping.
err_t sa_munmap_all_except(void *const *keep, u64 count);
int munmap(void *addr, size_t length);
#define MS_ASYNC (1 << 0)
#define MS_SYNC (1 << 1)
#define MS_INVALIDATE (1 << 2)
int msync(void *addr, size_t length, int flags);
#endif // KERNEL
#ifdef __cplusplus
}
#endif
#endif // SYS_MMAN_H
