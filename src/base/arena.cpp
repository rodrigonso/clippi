#include "base/arena.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#if defined(__SANITIZE_ADDRESS__)
#define CLIPPI_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CLIPPI_ASAN 1
#endif
#endif

#if defined(CLIPPI_ASAN)
#include <sanitizer/asan_interface.h>
#define CLIPPI_ASAN_POISON(ptr, len) ASAN_POISON_MEMORY_REGION((ptr), (len))
#define CLIPPI_ASAN_UNPOISON(ptr, len) ASAN_UNPOISON_MEMORY_REGION((ptr), (len))
#else
#define CLIPPI_ASAN_POISON(ptr, len) ((void)0)
#define CLIPPI_ASAN_UNPOISON(ptr, len) ((void)0)
#endif

static const usize ARENA_RESERVE_CHUNK = (usize)64 * 1024;

static usize ArenaPageSize() {
#if defined(_WIN32)
  static volatile long cached = 0;
  long v = InterlockedCompareExchange(&cached, 0, 0);
  if (v) return (usize)v;
  SYSTEM_INFO si = {};
  GetSystemInfo(&si);
  long page = si.dwPageSize ? (long)si.dwPageSize : 4096;
  InterlockedExchange(&cached, page);
  return (usize)page;
#else
  static usize cached = 0;
  usize v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (v) return v;
  long ps = sysconf(_SC_PAGESIZE);
  usize page = ps > 0 ? (usize)ps : 4096;
  __atomic_store_n(&cached, page, __ATOMIC_RELAXED);
  return page;
#endif
}

static usize RoundUp(usize value, usize granularity) {
  return (value + (granularity - 1)) & ~(granularity - 1);
}

static void ArenaCommitTo(Arena* a, usize targetUsed) {
  usize target = RoundUp(targetUsed, ArenaPageSize());
  if (target > a->Reserved) target = a->Reserved;
  if (target <= a->Committed) return;
#if defined(_WIN32)
  void* p = VirtualAlloc(a->Base + a->Committed, target - a->Committed, MEM_COMMIT, PAGE_READWRITE);
  if (!p) CLIPPI_TRAP();
#else
  if (mprotect(a->Base + a->Committed, target - a->Committed, PROT_READ | PROT_WRITE) != 0) CLIPPI_TRAP();
#endif
  CLIPPI_ASAN_POISON(a->Base + a->Committed, target - a->Committed);
  a->Committed = target;
}

Arena ArenaCreate(usize reserveBytes) {
  Arena a = {};
  usize reserve = RoundUp(reserveBytes, ARENA_RESERVE_CHUNK);
#if defined(_WIN32)
  a.Base = (byte*)VirtualAlloc(nullptr, reserve, MEM_RESERVE, PAGE_READWRITE);
  if (!a.Base) CLIPPI_TRAP();
#else
  void* p = mmap(nullptr, reserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) CLIPPI_TRAP();
  a.Base = (byte*)p;
#endif
  a.Reserved = reserve;
  a.Committed = 0;
  a.Used = 0;
  return a;
}

void* ArenaAlloc(Arena* a, usize size, usize align) {
  usize mask = align - 1;
  usize pos = (a->Used + mask) & ~mask;
  FFI(pos > a->Reserved || size > a->Reserved - pos);
  usize newUsed = pos + size;
  if (newUsed > a->Committed) ArenaCommitTo(a, newUsed);
  CLIPPI_ASAN_UNPOISON(a->Base + pos, size);
  a->Used = newUsed;
  return a->Base + pos;
}

void ArenaReset(Arena* a) {
  if (a->Base && a->Used) CLIPPI_ASAN_POISON(a->Base, a->Used);
  a->Used = 0;
}

void ArenaResetSecure(Arena* a) {
  if (a->Base && a->Used) CLIPPI_ASAN_UNPOISON(a->Base, a->Used);
  Memory_Zero(a->Base, a->Used);
  ArenaReset(a);
}

void ArenaTrim(Arena* a, usize keepBytes) {
  if (!a->Base) return;
  FFI(a->Used > keepBytes);
  if (keepBytes >= a->Committed) return;
  usize keep = RoundUp(keepBytes, ArenaPageSize());
  if (keep >= a->Committed) return;
  CLIPPI_ASAN_UNPOISON(a->Base + keep, a->Committed - keep);
#if defined(_WIN32)
  if (!VirtualFree(a->Base + keep, a->Committed - keep, MEM_DECOMMIT)) CLIPPI_TRAP();
#else
  madvise(a->Base + keep, a->Committed - keep, MADV_FREE);
  if (mprotect(a->Base + keep, a->Committed - keep, PROT_NONE) != 0) CLIPPI_TRAP();
#endif
  a->Committed = keep;
}

void ArenaRestore(Arena* a, usize pos) {
  FFI(pos > a->Used);
  if (a->Base && a->Used > pos) CLIPPI_ASAN_POISON(a->Base + pos, a->Used - pos);
  a->Used = pos;
}

void ArenaRelease(Arena* a) {
  if (!a->Base) return;
  if (a->Committed) CLIPPI_ASAN_UNPOISON(a->Base, a->Committed);
#if defined(_WIN32)
  VirtualFree(a->Base, 0, MEM_RELEASE);
#else
  munmap(a->Base, a->Reserved);
#endif
  *a = Arena{};
}

void ArenaReleaseSecure(Arena* a) {
  ArenaResetSecure(a);
  ArenaRelease(a);
}
