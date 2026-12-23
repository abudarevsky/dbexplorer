#include "allocation_fault.hpp"

#include <cstdlib>
#include <new>

namespace dbexplorer_test {
// Internal to this file: the counter is the replacement allocator's own state.
// Process-wide and zero while unarmed. A function local static needs no
// allocation of its own, which matters because it is read from inside the
// replacement allocator below.
std::size_t& remaining_count() noexcept {
  static std::size_t remaining = 0;
  return remaining;
}

void AllocationFault::arm(std::size_t allocations_until_failure) noexcept {
  remaining_count() = allocations_until_failure;
}

void AllocationFault::disarm() noexcept { remaining_count() = 0; }

std::size_t AllocationFault::remaining() noexcept { return remaining_count(); }

}  // namespace dbexplorer_test

// The replacement is linked into the test binary for every allocation. An empty
// allocation still has to return a distinct pointer, so it asks for one byte.
void* operator new(std::size_t size) {
  std::size_t& remaining = dbexplorer_test::remaining_count();
  if (remaining != 0 && --remaining == 0) throw std::bad_alloc{};
  void* memory = std::malloc(size == 0 ? 1 : size);
  if (memory == nullptr) throw std::bad_alloc{};
  return memory;
}

void* operator new[](std::size_t size) { return operator new(size); }

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
