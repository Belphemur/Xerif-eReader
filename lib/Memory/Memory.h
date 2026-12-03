#pragma once

// ESP-IDF (real firmware build) exposes heap_caps_malloc; the host unit-test
// build does not. Gate the include + PSRAM helpers so the host test (which
// does NOT define ESP_PLATFORM / BOARD_HAS_PSRAM) compiles cleanly with the
// non-PSRAM makeUniqueNoThrow overloads only.
#ifdef ESP_PLATFORM
#include <Arduino.h>
#include <esp_heap_caps.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

// Nothrow versions of std::make_unique. Return nullptr on allocation failure
// instead of calling abort() (the default when exceptions are disabled on ESP32).
//
// Single object:
//   auto obj = makeUniqueNoThrow<PNG>();
//   if (!obj) { LOG_ERR("TAG", "OOM"); return false; }
//
// Array:
//   auto buf = makeUniqueNoThrow<uint8_t[]>(size);
//   if (!buf) { LOG_ERR("TAG", "OOM"); return false; }
//   buf[0] = 0xFF;
//   someApi(buf.get(), size);
//
// PSRAM variants (heap_caps_malloc MALLOC_CAP_SPIRAM). The same nothrow /
// nullptr-on-OOM semantics; the deleter calls heap_caps_free (not free) so
// the buffer is correctly released to the PSRAM heap.
//
//   auto ctx = makeUniqueNoThrowPsram<BuildContext>();
//   auto buf = makeUniqueNoThrowPsram<uint8_t[]>(size);
//

template <typename T, typename... Args>
  requires(!std::is_array_v<T>)
std::unique_ptr<T> makeUniqueNoThrow(Args&&... args) {
  return std::unique_ptr<T>(new (std::nothrow) T(std::forward<Args>(args)...));
}

template <typename T>
  requires std::is_unbounded_array_v<T>
std::unique_ptr<T> makeUniqueNoThrow(size_t count) {
  using Elem = std::remove_extent_t<T>;
  return std::unique_ptr<T>(new (std::nothrow) Elem[count]());
}

// PSRAM-backed nothrow allocator. heap_caps_malloc(MALLOC_CAP_SPIRAM) places
// the allocation in PSRAM (or returns nullptr if PSRAM is full / unsupported).
// The custom deleter calls the destructor and heap_caps_free (matching cap),
// NOT free() — heap_caps_malloc memory must be released with heap_caps_free.
// Only defined on ESP builds (need esp_heap_caps.h). On the host unit-test
// build (which has no ESP_PLATFORM) the makeUniqueNoThrow<T> overloads above
// remain available and the calls at call sites are gated by #ifdef
// BOARD_HAS_PSRAM (which is also undefined on host).
#ifdef ESP_PLATFORM
template <typename T, typename... Args>
  requires(!std::is_array_v<T>)
auto makeUniqueNoThrowPsram(Args&&... args) {
  using Deleter = void (*)(T*);
  void* p = heap_caps_malloc(sizeof(T), MALLOC_CAP_SPIRAM);
  if (!p) return std::unique_ptr<T, Deleter>(static_cast<T*>(nullptr), nullptr);
  T* obj = new (p) T(std::forward<Args>(args)...);
  return std::unique_ptr<T, Deleter>(obj, [](T* t) noexcept {
    if (t) {
      t->~T();
      heap_caps_free(t);
    }
  });
}

template <typename T>
  requires std::is_unbounded_array_v<T>
auto makeUniqueNoThrowPsram(size_t count) {
  using Elem = std::remove_extent_t<T>;
  using Deleter = void (*)(T*);
  void* p = heap_caps_malloc(count * sizeof(Elem), MALLOC_CAP_SPIRAM);
  if (!p) return std::unique_ptr<T, Deleter>(static_cast<T*>(nullptr), nullptr);
  Elem* arr = static_cast<Elem*>(p);
  return std::unique_ptr<T, Deleter>(arr, [](T* t) noexcept { heap_caps_free(t); });
}
#endif  // ESP_PLATFORM

// Raw pool allocation pair: PSRAM first on PSRAM builds, DRAM fallback.
// A block returned by poolMalloc() MUST be released with poolFree(). Both
// ESP-IDF allocations come from the caps heap and heap_caps_free() accepts either.
inline void* poolMalloc(size_t size) {
#if defined(BOARD_HAS_PSRAM) && defined(ESP_PLATFORM)
  if (void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM)) return p;
  return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
  return malloc(size);
#endif
}

inline void poolFree(void* p) {
#if defined(BOARD_HAS_PSRAM) && defined(ESP_PLATFORM)
  heap_caps_free(p);
#else
  free(p);
#endif
}

// Minimal STL allocator over poolMalloc/poolFree: PSRAM-resident on
// BOARD_HAS_PSRAM firmware builds, plain malloc on host/non-PSRAM builds. Use
// it for containers whose contents must not eat DRAM (e.g. the ZIP entry
// caches in ZipFile/Epub).
//
// Nothrow contract: allocate() returns nullptr on failure instead of throwing
// std::bad_alloc. A container must therefore be given a checked reserve before
// insertion (see ReservedPoolAllocator); handing it a null allocation would
// construct elements at address zero. tryAllocate() is the fallible seam for
// that reserve.
template <typename T>
struct PoolAllocator {
  using value_type = T;
  using size_type = std::size_t;
  using difference_type = std::ptrdiff_t;
  using propagate_on_container_move_assignment = std::true_type;
  using is_always_equal = std::true_type;

  PoolAllocator() noexcept = default;
  // Non-explicit by design: allocator rebinding/interop relies on the
  // implicit conversion (std::allocator's converting ctor is non-explicit
  // too), so the noExplicitConstructor style finding is suppressed.
  template <typename U>
  PoolAllocator(const PoolAllocator<U>&) noexcept {}  // cppcheck-suppress noExplicitConstructor

  template <typename U>
  struct rebind {
    using other = PoolAllocator<U>;
  };

  // Static members are permitted by the allocator requirements (containers
  // reach them through allocator_traits, which handles both forms); stateless
  // over the shared pool, so nothing needs the instance.
  static T* tryAllocate(std::size_t n) noexcept { return static_cast<T*>(poolMalloc(n * sizeof(T))); }
  static T* allocate(std::size_t n) noexcept { return tryAllocate(n); }
  static void deallocate(T* p, std::size_t /*n*/) noexcept { poolFree(p); }

  // Stateless over one shared pool: all instances compare equal.
  template <typename U>
  bool operator==(const PoolAllocator<U>&) const noexcept {
    return true;
  }
  template <typename U>
  bool operator!=(const PoolAllocator<U>&) const noexcept {
    return false;
  }
};

// PoolAllocator with one caller-checked block reserved for the first
// allocate() call. Use tryAllocate() to test that block before constructing a
// container, so OOM can be reported instead of reaching a null destination.
// The reserved capacity must cover every later insert; the fallback exists only
// for an unforeseen growth and keeps the same nothrow pool route.
template <typename T>
struct ReservedPoolAllocator {
  using value_type = T;
  using size_type = std::size_t;
  using difference_type = std::ptrdiff_t;
  using propagate_on_container_move_assignment = std::true_type;
  using is_always_equal = std::false_type;

  T* reserved = nullptr;
  size_type reservedCount = 0;

  ReservedPoolAllocator() noexcept = default;
  ReservedPoolAllocator(T* block, size_type count) noexcept : reserved(block), reservedCount(count) {}

  template <typename U>
  // cppcheck-suppress noExplicitConstructor
  ReservedPoolAllocator(const ReservedPoolAllocator<U>& other) noexcept
      : reserved(other.reserved), reservedCount(other.reservedCount) {}

  template <typename U>
  struct rebind {
    using other = ReservedPoolAllocator<U>;
  };

  T* allocate(size_type n) {
    if (reserved && n <= reservedCount) {
      T* block = reserved;
      reserved = nullptr;
      return block;
    }
    return PoolAllocator<T>::allocate(n);
  }
  static void deallocate(T* p, size_type /*n*/) noexcept { poolFree(p); }

  template <typename U>
  bool operator==(const ReservedPoolAllocator<U>& other) const noexcept {
    return reserved == other.reserved && reservedCount == other.reservedCount;
  }
  template <typename U>
  bool operator!=(const ReservedPoolAllocator<U>& other) const noexcept {
    return !(*this == other);
  }
};

// Bump arena split across several checked pool blocks. A container whose
// insert path must never see a null allocation reserves every segment before
// construction; later allocations are carved from the segments. Splitting
// keeps the largest contiguous requirement small on the no-PSRAM target.
struct PoolArena {
  static constexpr size_t kMaxBlocks = 8;

  uint8_t* blocks[kMaxBlocks] = {};
  size_t blockBytes = 0;
  size_t used[kMaxBlocks] = {};
  size_t failures = 0;

  void addBlock(uint8_t* block, size_t bytes) noexcept {
    for (size_t i = 0; i < kMaxBlocks; ++i) {
      if (blocks[i]) continue;
      blocks[i] = block;
      used[i] = 0;
      blockBytes = bytes;
      return;
    }
    ++failures;
  }

  void* take(size_t bytes, size_t alignment) noexcept {
    if (bytes == 0 || blockBytes == 0) return nullptr;
    for (size_t i = 0; i < kMaxBlocks; ++i) {
      if (!blocks[i]) continue;
      const auto address = reinterpret_cast<uintptr_t>(blocks[i] + used[i]);
      const size_t padding = (alignment - address % alignment) % alignment;
      if (padding > blockBytes - used[i] || bytes > blockBytes - used[i] - padding) continue;
      void* p = blocks[i] + used[i] + padding;
      used[i] += padding + bytes;
      return p;
    }
    ++failures;
    return nullptr;
  }

  size_t usedBytes() const noexcept {
    size_t total = 0;
    for (size_t i = 0; i < kMaxBlocks; ++i) total += used[i];
    return total;
  }

  size_t capacityBytes() const noexcept {
    size_t count = 0;
    for (size_t i = 0; i < kMaxBlocks; ++i) count += blocks[i] ? 1 : 0;
    return count * blockBytes;
  }
};

// Allocator over a PoolArena. Rebinding keeps the same arena (std::deque
// allocates both a pointer map and element nodes); deallocation is a no-op
// because the owner releases the whole arena at once. ReservedPoolAllocator
// serves one checked allocation only, so it cannot cover a deque's map plus
// many node blocks and its allocator rebinds.

template <typename T>
struct BoundedPoolAllocator {
  using value_type = T;
  using size_type = std::size_t;
  using difference_type = std::ptrdiff_t;
  using propagate_on_container_move_assignment = std::true_type;
  using is_always_equal = std::false_type;

  PoolArena* arena = nullptr;

  BoundedPoolAllocator() noexcept = default;
  explicit BoundedPoolAllocator(PoolArena* a) noexcept : arena(a) {}

  template <typename U>
  BoundedPoolAllocator(const BoundedPoolAllocator<U>& other) noexcept : arena(other.arena) {}

  template <typename U>
  struct rebind {
    using other = BoundedPoolAllocator<U>;
  };

  T* allocate(size_type n) {
    if (n == 0 || n > SIZE_MAX / sizeof(T)) return nullptr;
    return static_cast<T*>(arena ? arena->take(n * sizeof(T), alignof(T)) : nullptr);
  }
  static void deallocate(T*, size_type) noexcept {}

  template <typename U>
  bool operator==(const BoundedPoolAllocator<U>& other) const noexcept {
    return arena == other.arena;
  }
  template <typename U>
  bool operator!=(const BoundedPoolAllocator<U>& other) const noexcept {
    return !(*this == other);
  }
};

// RAII wrapper for a byte buffer allocated via poolMalloc / released via poolFree.
// Eliminates per-call-site #ifdef BOARD_HAS_PSRAM and the error-prone
// std::unique_ptr<uint8_t[], void(*)(void*)> boilerplate. PoolDeleter is
// stateless (zero bytes via EBO), so PoolBytes is the same footprint as a raw
// pointer — no extra cost on constrained cores.
//
// Usage:
//   PoolBytes buf = poolMakeBytes(size);
//   if (!buf) { LOG_ERR(TAG, "OOM"); return false; }
//   uint8_t* data = buf.get();     // valid for the scope

struct PoolDeleter {
  void operator()(void* p) const noexcept { poolFree(p); }
};

using PoolBytes = std::unique_ptr<uint8_t[], PoolDeleter>;

inline PoolBytes poolMakeBytes(size_t size) { return PoolBytes{static_cast<uint8_t*>(poolMalloc(size))}; }

// poolMakeBytes with a guaranteed block alignment: the default heap guarantees
// only 4 bytes (heap_caps UNALIGNED_MEM_ALIGNMENT_BYTES), which is not enough
// for blocks that host typed views carved at internal offsets (uint64
// accumulators, uint32 weights). ESP-IDF serves both tiers through
// heap_caps_aligned_alloc (its free() routes to heap_caps_free, matching
// poolFree); the host uses std::aligned_alloc (size rounded to the C
// multiple-of-alignment requirement).
inline PoolBytes poolMakeAlignedBytes(size_t align, size_t size) {
#if defined(ESP_PLATFORM)
#if defined(BOARD_HAS_PSRAM)
  if (void* p = heap_caps_aligned_alloc(align, size, MALLOC_CAP_SPIRAM)) {
    return PoolBytes{static_cast<uint8_t*>(p)};
  }
  return PoolBytes{static_cast<uint8_t*>(heap_caps_aligned_alloc(align, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT))};
#else
  return PoolBytes{static_cast<uint8_t*>(heap_caps_aligned_alloc(align, size, MALLOC_CAP_DEFAULT))};
#endif
#else
  if (size % align != 0) size += align - (size % align);
  return PoolBytes{static_cast<uint8_t*>(std::aligned_alloc(align, size))};
#endif
}

// PSRAM-only block pair for sites whose no-DRAM-fallback contract is
// load-bearing. On the host there is no PSRAM, so this collapses to the pool
// route and host tests can still exercise the owner/deleter shape.
inline void* psramBlockAlloc(size_t align, size_t size) noexcept {
#if defined(ESP_PLATFORM)
  return heap_caps_aligned_alloc(align, size, MALLOC_CAP_SPIRAM);
#else
  return poolMakeAlignedBytes(align, size).release();
#endif
}

inline void psramBlockFree(void* p) noexcept {
#if defined(ESP_PLATFORM)
  heap_caps_free(p);
#else
  poolFree(p);
#endif
}

// Largest block the default allocator can currently serve for a heap
// allocation. With SPIRAM_USE_MALLOC the sdkconfig's internal-only threshold
// (SPIRAM_MALLOC_ALWAYSINTERNAL) only sets preference order — ≤threshold tries
// DRAM first, >threshold tries PSRAM first — and both fall back to the other
// heap, so an allocation succeeds if either pool can serve it. Non-PSRAM
// builds always answer with the DRAM largest block.
#ifdef ESP_PLATFORM
inline uint32_t poolMaxAllocFor(size_t size) {
#if defined(BOARD_HAS_PSRAM)
  (void)size;
  const uint32_t psram = ESP.getMaxAllocPsram();
  const uint32_t dram = ESP.getMaxAllocHeap();
  return psram > dram ? psram : dram;
#else
  (void)size;
  return ESP.getMaxAllocHeap();
#endif
}
#else
// Host unit-test build: no ESP heaps to query. Suites that exercise heap
// gates provide a strong poolMaxAllocForHostFallback(); the weak default
// answers unbounded so gates pass everywhere else.
uint32_t poolMaxAllocForHostFallback() __attribute__((weak));
inline uint32_t poolMaxAllocFor(size_t) {
  return poolMaxAllocForHostFallback ? poolMaxAllocForHostFallback() : UINT32_MAX;
}
#endif  // ESP_PLATFORM

// Helper struct to call a cleanup function on exit from any scope.
// Use with a lambda to avoid unnecessary allocations from std::function/std::bind:
// Example:
//   auto jpeg = makeUniqueNoThrow<JPEGDEC>();
//   ScopedCleanup cleanup{[&jpeg]{ jpeg->close(); }};
//
template <typename F>
struct [[nodiscard]] ScopedCleanup final {
  const F fn;
  explicit ScopedCleanup(F f) : fn{std::move(f)} {}
  ScopedCleanup(const ScopedCleanup&) = delete;
  ScopedCleanup& operator=(const ScopedCleanup&) = delete;
  ScopedCleanup(ScopedCleanup&&) = delete;
  ScopedCleanup& operator=(ScopedCleanup&&) = delete;
  ~ScopedCleanup() { fn(); }
};

template <typename F>
ScopedCleanup(F) -> ScopedCleanup<F>;

// Trim a vector's capacity to its size once it has stopped growing.
// std::vector::shrink_to_fit() is a no-op in libstdc++ when exceptions are
// disabled, so move the elements into a fresh buffer instead. Keeps the
// allocator. Invalidates pointers and iterators into `v`.
template <typename T, typename A>
void shrinkToFit(std::vector<T, A>& v) {
  if (v.capacity() == v.size()) return;
  std::vector<T, A>(std::make_move_iterator(v.begin()), std::make_move_iterator(v.end()), v.get_allocator()).swap(v);
}
