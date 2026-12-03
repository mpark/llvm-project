//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

// UNSUPPORTED: c++03, c++11, c++14, c++17, c++20, c++23, c++26
// ADDITIONAL_COMPILE_FLAGS: -fpattern-matching

#include <array>
#include <cassert>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <tuple>
#include <variant>

template <int... Values>
constexpr bool range_and_pack(const std::array<int, 1 + sizeof...(Values)>& value) {
  return match(value, case [1 ... 3, Values...]);
}

static_assert(range_and_pack<4, 5>({1, 4, 5}));
static_assert(range_and_pack<4, 5>({3, 4, 5}));
static_assert(!range_and_pack<4, 5>({4, 4, 5}));
static_assert(!range_and_pack<4, 5>({2, 4, 6}));

template <class... Types>
constexpr bool range_and_declarations(const std::tuple<int, Types...>& value) {
  return match(value, case [1 ... 3, Types... values]);
}

static_assert(range_and_declarations(std::tuple{2, 4, 5}));
static_assert(!range_and_declarations(std::tuple{4, 4, 5}));

constexpr int optional_range(std::optional<int> value) {
  return match (value) {
    case { 1 ... 3 } => 1;
    case { int } => 0;
    case {} => -1;
  };
}

static_assert(optional_range(1) == 1);
static_assert(optional_range(3) == 1);
static_assert(optional_range(4) == 0);
static_assert(optional_range(std::nullopt) == -1);

struct Remaining {
  constexpr int read() const { return 7; }
};

constexpr int coverage_directs_instantiation(std::variant<bool, Remaining> value) {
  return match (value) {
    case { false ... true } => 1;
    case { const auto& payload } => payload.read();
  };
}

static_assert(coverage_directs_instantiation(false) == 1);
static_assert(coverage_directs_instantiation(true) == 1);
static_assert(coverage_directs_instantiation(Remaining{}) == 7);

using PairAlternatives =
    std::variant<std::pair<signed char, int>, std::pair<long, long>>;

constexpr bool generic_range(PairAlternatives value) {
  return match (value) {
    case { [-1000 ... 1000, auto x] } => x == 7;
    case _ => false;
  };
}

static_assert(generic_range(std::pair<signed char, int>{-128, 7}));
static_assert(generic_range(std::pair<signed char, int>{127, 7}));
static_assert(generic_range(std::pair<long, long>{-1000, 7}));
static_assert(generic_range(std::pair<long, long>{1000, 7}));
static_assert(!generic_range(std::pair<long, long>{-1001, 7}));
static_assert(!generic_range(std::pair<long, long>{1001, 7}));

template <class T>
constexpr bool entire_domain(T value) {
  return match (value) {
    case std::numeric_limits<T>::min() ... std::numeric_limits<T>::max() => true;
  };
}

static_assert(entire_domain(std::numeric_limits<int>::min()));
static_assert(entire_domain(std::numeric_limits<int>::max()));
static_assert(entire_domain(std::numeric_limits<long long>::min()));
static_assert(entire_domain(std::numeric_limits<long long>::max()));
static_assert(entire_domain(std::numeric_limits<unsigned long long>::max()));
static_assert(entire_domain(std::numeric_limits<signed char>::min()));
static_assert(entire_domain(std::numeric_limits<signed char>::max()));

template <class T>
constexpr bool partial_range(T value) {
  return match(value, case -3 ... 3);
}

static_assert(!partial_range(static_cast<signed char>(-4)));
static_assert(partial_range(static_cast<signed char>(-3)));
static_assert(partial_range(static_cast<signed char>(0)));
static_assert(partial_range(static_cast<signed char>(3)));
static_assert(!partial_range(static_cast<signed char>(4)));

constexpr bool unsigned_char_range(unsigned char value) {
  return match(value, case 1 ... 3);
}

static_assert(!unsigned_char_range(0));
static_assert(unsigned_char_range(1));
static_assert(unsigned_char_range(3));
static_assert(!unsigned_char_range(4));

constexpr int product_range(const std::pair<signed char, bool>& value) {
  return match (value) {
    case [-128 ... -1, false ... true] => 1;
    case [0 ... 127, false ... true] => 2;
  };
}

static_assert(product_range({-128, false}) == 1);
static_assert(product_range({-1, true}) == 1);
static_assert(product_range({0, false}) == 2);
static_assert(product_range({127, true}) == 2);

struct Item {
  int value;
  int* reads;

  template <std::size_t Index>
  int get() const {
    static_assert(Index == 0);
    ++*reads;
    return value;
  }
};

template <>
struct std::tuple_size<Item> : std::integral_constant<std::size_t, 1> {};

template <>
struct std::tuple_element<0, Item> {
  using type = int;
};

bool item_range(const Item& item) {
  return match(item, case [1 ... 3]);
}

int variant_range(const std::variant<int, std::string, float>& value) {
  return match (value) {
    case { 1 ... 3 } => 1;
    case { float } => 2;
    case _ => 0;
  };
}

int main(int, char**) {
  assert(variant_range(1) == 1);
  assert(variant_range(3) == 1);
  assert(variant_range(4) == 0);
  assert(variant_range(std::string("text")) == 0);
  assert(variant_range(2.0f) == 2);

  for (int value = -128; value <= 127; ++value) {
    auto narrow = static_cast<signed char>(value);
    assert(partial_range(narrow) == (value >= -3 && value <= 3));
    assert(product_range({narrow, false}) == (value < 0 ? 1 : 2));
    assert(product_range({narrow, true}) == (value < 0 ? 1 : 2));
  }
  for (int value = 0; value <= 255; ++value)
    assert(unsigned_char_range(static_cast<unsigned char>(value)) ==
           (value >= 1 && value <= 3));

  for (int value : {0, 1, 2, 3, 4}) {
    int reads = 0;
    assert(item_range(Item{value, &reads}) == (value >= 1 && value <= 3));
    assert(reads == 1);
  }
  return 0;
}
