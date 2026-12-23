#pragma once

#include <cstddef>

namespace dbexplorer_test {

// A deliberate fault seam for the boundary tests: it makes the process-wide
// `operator new` fail exactly one allocation, so the failure paths that only a
// memory error can reach are exercised instead of merely reasoned about.
//
// The replacement allocator lives in `allocation_fault.cpp`. While this guard is
// unarmed it is a plain forwarding allocator, so no test that does not arm it can
// observe it. Arming counts allocations down from
// `allocations_until_failure` and throws `std::bad_alloc` on the last one; the
// guard disarms itself there, so one failing allocation cannot cascade into the
// test framework's own allocations.
//
// Single threaded by design: the counter belongs to the process, and the tests
// that arm it run one statement at a time.
class AllocationFault {
 public:
  // Fails the `allocations_until_failure`-th allocation made from here on. Zero
  // means "do not fail anything".
  static void arm(std::size_t allocations_until_failure) noexcept;
  static void disarm() noexcept;
  // Allocations still allowed before the guard fails one; zero while unarmed.
  [[nodiscard]] static std::size_t remaining() noexcept;
};

}  // namespace dbexplorer_test
