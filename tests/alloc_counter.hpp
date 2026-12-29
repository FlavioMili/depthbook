#pragma once

#include <cstddef>

// Global operator new/delete replacement that only counts (defined in
// alloc_counter.cpp). Used to prove the steady state does not allocate.
namespace depthbook::test
{
[[nodiscard]] std::size_t allocation_count() noexcept;
} // namespace depthbook::test
