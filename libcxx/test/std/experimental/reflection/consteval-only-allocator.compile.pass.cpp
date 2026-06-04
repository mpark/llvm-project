//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

// UNSUPPORTED: c++03, c++11, c++14, c++17, c++20, c++23
// ADDITIONAL_COMPILE_FLAGS: -freflection

#include <memory>
#include <meta>
#include <vector>

consteval bool test_allocator() {
  std::allocator<std::meta::info> allocator;
  auto result = allocator.allocate_at_least(2);
  std::construct_at(result.ptr, ^^int);
  std::construct_at(result.ptr + 1, ^^long);
  bool matches = result.count >= 2 && result.ptr[0] == (^^int) && result.ptr[1] == (^^long);
  std::destroy_at(result.ptr + 1);
  std::destroy_at(result.ptr);
  allocator.deallocate(result.ptr, result.count);
  return matches;
}

consteval bool test_vector() {
  std::vector<std::meta::info> types{^^int, ^^long};
  return types.size() == 2 && types[0] == (^^int) && types[1] == (^^long);
}

static_assert(test_allocator());
static_assert(test_vector());
