//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

// UNSUPPORTED: c++03, c++11, c++14, c++17, c++20, c++23, c++26
// UNSUPPORTED: gcc
// XFAIL: has-no-cxx-module-support

// ADDITIONAL_COMPILE_FLAGS: -fno-modules -fpattern-matching
// MODULE_DEPENDENCIES: std

import std;

static_assert(std::alternative_info{^^int}.info == ^^int);

enum class State { stopped, started };

struct Device {
  State state;
};

template <>
struct std::alternative_traits<Device> {
  static constexpr std::alternative_info alternatives[] = {^^State::stopped, ^^State::started};
  static constexpr bool has_residual_states = false;

  static constexpr State index(const Device& device) noexcept { return device.state; }
};

template <class T>
constexpr int read_nullable(const T& value) {
  return match (value) {
    case { int x } => x;
    case {} => -1;
  };
}

constexpr int read_variant(const std::variant<int, long>& value) {
  return match (value) {
    case { int x } => x;
    case { long x } => static_cast<int>(x);
    case _ => -1;
  };
}

constexpr int read_expected(const std::expected<int, int>& value) {
  return match (value) {
    case { .value: int x } => x;
    case { .error: int x } => -x;
  };
}

constexpr int read_void_expected(const std::expected<void, int>& value) {
  return match (value) {
    case { void } => 0;
    case { int x } => x;
  };
}

constexpr bool started(const Device& device) {
  return match (device) {
    case State::stopped => false;
    case State::started => true;
  };
}

constexpr int ordering(std::strong_ordering value) {
  return match (value) {
    case std::strong_ordering::less => -1;
    case std::strong_ordering::equal => 0;
    case std::strong_ordering::greater => 1;
  };
}

constexpr bool test() {
  int value = 42;
  int* pointer = &value;
  using VoidTraits = std::alternative_traits<void*>;
  static_assert(std::is_void_v<decltype(VoidTraits::get<VoidTraits::state::value>(std::declval<void*&>()))>);
  if (read_nullable(pointer) != 42 || read_nullable(static_cast<int*>(nullptr)) != -1)
    return false;
  if (read_nullable(std::optional<int>{42}) != 42 || read_nullable(std::optional<int>{}) != -1)
    return false;
  if (read_nullable(std::make_unique<int>(42)) != 42 || read_nullable(std::unique_ptr<int>{}) != -1)
    return false;
  if (read_variant(std::variant<int, long>{42}) != 42 || read_variant(std::variant<int, long>{7L}) != 7)
    return false;
  if (read_expected(std::expected<int, int>{42}) != 42 ||
      read_expected(std::expected<int, int>{std::unexpected(7)}) != -7)
    return false;
  if (read_void_expected(std::expected<void, int>{}) != 0 ||
      read_void_expected(std::expected<void, int>{std::unexpected(7)}) != 7)
    return false;
  if (started(Device{State::stopped}) || !started(Device{State::started}))
    return false;
  return ordering(std::strong_ordering::less) == -1 && ordering(std::strong_ordering::equal) == 0 &&
         ordering(std::strong_ordering::greater) == 1;
}

static_assert(test());

int main(int, char**) {
  if (!test() || read_nullable(std::make_shared<int>(42)) != 42 || read_nullable(std::shared_ptr<int>{}) != -1)
    return 1;
  std::any value = 42;
  return match (value) {
    case { int x } => x == 42 ? 0 : 1;
    case _ => 1;
  };
}
