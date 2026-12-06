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
#include <compare>
#include <cstddef>
#include <deque>
#include <iterator>
#include <limits>
#include <list>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

template <class Range>
constexpr bool pair(const Range& value) {
  return match(value, case [1, 2]);
}

template <class Range>
constexpr bool triple(const Range& value) {
  return match(value, case [1, 2, 3]);
}

template <class Range>
constexpr bool trailing_triple(const Range& value) {
  return match(value, case [..., 1, 2, 3]);
}

template <class Range>
constexpr int ends(const Range& value) {
  return match(value) {
    case [auto first, ..., auto last] => first + last;
    case _ => -1;
  };
}

template <class Range>
int prefix(const Range& value) {
  return match(value) {
    case [1, ...] => 1;
    case [2, ...] => 2;
    case [3, ...] => 3;
    case _ => 0;
  };
}

constexpr int numbers[] = {1, 2, 3};
static_assert(pair(std::span(numbers, 2)));
static_assert(triple(std::span(numbers)));
static_assert(trailing_triple(std::span(numbers)));
static_assert(!pair(std::span(numbers, 1)));
static_assert(!pair(std::span(numbers, 3)));
static_assert(ends(std::span(numbers)) == 4);
static_assert(ends(std::span(numbers, 1)) == -1);
static_assert(match(std::string_view("if"), case ['i', 'f']));
static_assert(!match(std::string_view("ifx"), case ['i', 'f']));
static_assert(match(std::string_view("include"), case ['i', ..., 'e']));
static_assert(match(std::string_view(""), case []));
static_assert(match(std::string_view("anything"), case [...]));

constexpr bool empty_or_nonempty(std::string_view value) {
  return match(value) {
    case [] => false;
    case [_, ...] => true;
  };
}
static_assert(!empty_or_nonempty(""));
static_assert(empty_or_nonempty("if"));
static_assert(match(std::array{1, 2}, case [1, 2]));
static_assert(match(std::tuple{1, 2}, case [1, 2]));

template <int... Values, class Range>
constexpr bool fixed_values(const Range& value) {
  return match(value, case [Values...]);
}
static_assert(fixed_values<1, 2>(std::span(numbers, 2)));
static_assert(!fixed_values<1, 2>(std::span(numbers, 3)));
static_assert(fixed_values<>(std::span(numbers, 0)));

template <class... Types, class Range>
constexpr int fixed_declarations(const Range& value) {
  return match(value) {
    case [Types... values] => (0 + ... + values);
    case _ => -1;
  };
}
static_assert(fixed_declarations<int, int>(std::span(numbers, 2)) == 3);
static_assert(fixed_declarations<int, int>(std::span(numbers, 3)) == -1);

constexpr int selected_condition() {
  if constexpr (case [auto value] = std::span(numbers, 1))
    return value;
  return 0;
}
static_assert(selected_condition() == 1);

constexpr char selected_element() {
  return match constexpr (std::string_view("if")) {
    case ['i', auto second] => second;
    case _ => '?';
  };
}
static_assert(selected_element() == 'f');

constexpr int boolean_prefix(std::span<const bool> value) {
  return match(value) {
    case [] => 0;
    case [true, ...] => 1;
    case [false, ...] => 2;
  };
}
constexpr bool bits[] = {false, true};
static_assert(boolean_prefix(std::span(bits, 0)) == 0);
static_assert(boolean_prefix(std::span(bits)) == 2);
static_assert(boolean_prefix(std::span(bits + 1, 1)) == 1);

int condition(const std::vector<int>& value) {
  if (case [auto first, ..., auto last] = value)
    return first + last;
  return -1;
}

struct NonMemberRange {
  const int* first;
  const int* last;

  friend constexpr const int* begin(const NonMemberRange& range) { return range.first; }
  friend constexpr const int* end(const NonMemberRange& range) { return range.last; }
};

static_assert(std::ranges::random_access_range<NonMemberRange>);
static_assert(std::ranges::sized_range<NonMemberRange>);
static_assert(pair(NonMemberRange{numbers, numbers + 2}));
static_assert(ends(NonMemberRange{numbers, numbers + 3}) == 4);

struct Counts {
  int sizes = 0;
  int begins = 0;
  int dereferences = 0;
  int iterators = 0;
};

struct CheckedIterator {
  using value_type = int;
  using difference_type = std::ptrdiff_t;
  using iterator_concept = std::random_access_iterator_tag;

  const int* position = nullptr;
  const int* first = nullptr;
  const int* last = nullptr;
  Counts* counts = nullptr;

  CheckedIterator() = default;
  CheckedIterator(const int* position, const int* first, const int* last, Counts* counts)
      : position(position), first(first), last(last), counts(counts) {
    ++counts->iterators;
  }
  CheckedIterator(const CheckedIterator& other)
      : position(other.position), first(other.first), last(other.last), counts(other.counts) {
    if (counts)
      ++counts->iterators;
  }
  ~CheckedIterator() {
    if (counts)
      --counts->iterators;
  }

  const int& operator*() const {
    assert(position >= first && position < last);
    assert(counts->iterators > 0);
    ++counts->dereferences;
    return *position;
  }
  const int& operator[](difference_type offset) const { return *(*this + offset); }
  CheckedIterator& operator++() {
    ++position;
    return *this;
  }
  CheckedIterator operator++(int) {
    auto copy = *this;
    ++*this;
    return copy;
  }
  CheckedIterator& operator--() {
    --position;
    return *this;
  }
  CheckedIterator operator--(int) {
    auto copy = *this;
    --*this;
    return copy;
  }
  CheckedIterator& operator+=(difference_type offset) {
    position += offset;
    return *this;
  }
  CheckedIterator& operator-=(difference_type offset) {
    position -= offset;
    return *this;
  }
  friend CheckedIterator operator+(CheckedIterator iterator, difference_type offset) { return iterator += offset; }
  friend CheckedIterator operator+(difference_type offset, CheckedIterator iterator) { return iterator += offset; }
  friend CheckedIterator operator+(CheckedIterator, std::size_t) = delete;
  friend CheckedIterator operator+(std::size_t, CheckedIterator) = delete;
  friend CheckedIterator operator-(CheckedIterator iterator, difference_type offset) { return iterator -= offset; }
  friend difference_type operator-(CheckedIterator left, CheckedIterator right) { return left.position - right.position; }
  friend bool operator==(CheckedIterator left, CheckedIterator right) { return left.position == right.position; }
  friend auto operator<=>(CheckedIterator left, CheckedIterator right) { return left.position <=> right.position; }
};

struct CheckedRange {
  const int* first;
  std::size_t count;
  Counts* counts;

  std::size_t size() const {
    ++counts->sizes;
    return count;
  }
  CheckedIterator begin() const {
    ++counts->begins;
    return {first, first, first + count, counts};
  }
  CheckedIterator end() const { return {first + count, first, first + count, counts}; }
};

struct ContiguousCheckedIterator : CheckedIterator {
  using CheckedIterator::CheckedIterator;
  using iterator_concept = std::contiguous_iterator_tag;

  const int* operator->() const { return position; }
  const int& operator[](difference_type offset) const { return *(*this + offset); }
  ContiguousCheckedIterator& operator++() {
    CheckedIterator::operator++();
    return *this;
  }
  ContiguousCheckedIterator operator++(int) {
    auto copy = *this;
    ++*this;
    return copy;
  }
  ContiguousCheckedIterator& operator--() {
    CheckedIterator::operator--();
    return *this;
  }
  ContiguousCheckedIterator operator--(int) {
    auto copy = *this;
    --*this;
    return copy;
  }
  ContiguousCheckedIterator& operator+=(difference_type offset) {
    position += offset;
    return *this;
  }
  ContiguousCheckedIterator& operator-=(difference_type offset) {
    position -= offset;
    return *this;
  }
  friend ContiguousCheckedIterator operator+(ContiguousCheckedIterator iterator, difference_type offset) {
    return iterator += offset;
  }
  friend ContiguousCheckedIterator operator+(difference_type offset, ContiguousCheckedIterator iterator) {
    return iterator += offset;
  }
  friend ContiguousCheckedIterator operator-(ContiguousCheckedIterator iterator, difference_type offset) {
    return iterator -= offset;
  }
  friend difference_type operator-(const ContiguousCheckedIterator& left, const ContiguousCheckedIterator& right) {
    return left.position - right.position;
  }
  friend bool operator==(const ContiguousCheckedIterator& left, const ContiguousCheckedIterator& right) {
    return left.position == right.position;
  }
  friend auto operator<=>(const ContiguousCheckedIterator& left, const ContiguousCheckedIterator& right) {
    return left.position <=> right.position;
  }
};

struct ContiguousCheckedRange : CheckedRange {
  ContiguousCheckedIterator begin() const {
    ++counts->begins;
    return {first, first, first + count, counts};
  }
  ContiguousCheckedIterator end() const { return {first + count, first, first + count, counts}; }
};

static_assert(std::ranges::random_access_range<CheckedRange>);
static_assert(std::ranges::sized_range<CheckedRange>);
static_assert(!std::ranges::contiguous_range<CheckedRange>);
static_assert(std::ranges::contiguous_range<ContiguousCheckedRange>);

template <class T>
concept OneElementPattern = requires(T& value) { match(value, case [1]); };
static_assert(!OneElementPattern<std::list<int>>);

enum class Byte : unsigned char { A = 1, B = 2, C = 3 };

int keyword(const std::string& value) {
  return match(value) {
    case ['i', 'f'] => 1;
    case ['f', 'o', 'r'] => 2;
    case ['d', 'o'] => 3;
    case ['e', 'l', 's', 'e'] => 4;
    case _ => 0;
  };
}

int optional_pair(const std::optional<std::vector<int>>& value) {
  return match(value) {
    case { [1, 2] } => 1;
    case { [...] } => 2;
    case {} => 0;
  };
}

int main(int, char**) {
  assert(selected_condition() == 1);
  assert(selected_element() == 'f');
  assert(boolean_prefix(std::span(bits)) == 2);
  assert(condition({1, 2, 3}) == 4);
  assert(condition({1}) == -1);
  assert(pair(std::vector{1, 2}));
  assert(!pair(std::vector{1}));
  assert(pair(std::deque{1, 2}));
  assert(triple(std::vector<short>{1, 2, 3}));
  assert(triple(std::vector<long long>{1, 2, 3}));
  assert(triple(std::deque{1, 2, 3}));
  assert((fixed_values<1, 2, 3>(std::span(numbers))));
  assert((fixed_declarations<int, int, int>(std::span(numbers)) == 6));
  assert(!triple(std::vector{1, 2}));
  assert(!triple(std::vector{1, 2, 4}));
  assert(trailing_triple(std::vector{0, 1, 2, 3}));
  assert(!trailing_triple(std::vector{1, 2}));
  assert(!trailing_triple(std::vector{1, 2, 3, 0}));
  assert(match(std::vector<signed char>{-1, 2, -3}, case [-1, 2, -3]));
  assert(match(std::vector<Byte>{Byte::A, Byte::B, Byte::C}, case [Byte::A, Byte::B, Byte::C]));
  assert(!match(std::vector<unsigned char>{255, 2}, case [-1LL, 2]));
  assert(match(std::vector<float>{-0.0f, 1.0f}, case [0.0f, 1.0f]));
  constexpr float nan = std::numeric_limits<float>::quiet_NaN();
  assert(!match(std::vector<float>{nan, 1.0f}, case [nan, 1.0f]));
  assert(ends(std::deque{1, 2, 3}) == 4);
  assert(match(std::vector<bool>{true, false}, case [true, false]));
  assert(match(std::vector<std::vector<int>>{{1, 2}, {3}}, case [[1, 2], [3]]));
  assert(keyword("if") == 1);
  assert(keyword("for") == 2);
  assert(keyword("do") == 3);
  assert(keyword("else") == 4);
  assert(keyword("ifx") == 0);
  assert(keyword(std::string("if\0", 3)) == 0);
  assert(optional_pair(std::nullopt) == 0);
  assert(optional_pair(std::vector{1, 2}) == 1);
  assert(optional_pair(std::vector{1, 2, 3}) == 2);

  Counts counts;
  ContiguousCheckedRange contiguous{{numbers, 3, &counts}};
  assert(triple(contiguous));
  assert(counts.sizes == 1 && counts.begins == 1 && counts.dereferences == 3);
  assert(counts.iterators == 0);
  counts = {};
  assert(trailing_triple(contiguous));
  assert(counts.sizes == 1 && counts.begins == 1 && counts.dereferences == 3);
  assert(counts.iterators == 0);
  counts = {};
  CheckedRange range{numbers, 1, &counts};
  assert(!pair(range));
  assert(counts.sizes == 1 && counts.begins == 0 && counts.dereferences == 0);
  range.count = 0;
  counts = {};
  assert(match(range, case []));
  assert(counts.sizes == 1 && counts.begins == 0 && counts.dereferences == 0);
  range.count = 3;
  counts = {};
  assert(match(range, case [1, ..., 3]));
  assert(counts.sizes == 1 && counts.begins == 1 && counts.dereferences == 2);
  assert(counts.iterators == 0);
  counts = {};
  assert(match(range, case [_, _, _]));
  assert(counts.sizes == 1 && counts.begins == 0 && counts.dereferences == 0);

  for (int i = 0; i != 3; ++i) {
    counts = {};
    assert(prefix(CheckedRange{numbers + i, std::size_t(3 - i), &counts}) == i + 1);
    assert(counts.sizes == 1 && counts.begins == 1 && counts.dereferences == 1);
    assert(counts.iterators == 0);
  }
  counts = {};
  assert(prefix(CheckedRange{numbers, 0, &counts}) == 0);
  assert(counts.sizes == 1 && counts.begins == 0 && counts.dereferences == 0);
  assert(counts.iterators == 0);

  counts = {};
  bool cond = true;
  int result = match(range) {
    case _ if (cond) => 7;
    case [1, 2, 3] => 8;
    case _ => 9;
  };
  assert(result == 7);
  assert(counts.sizes == 0 && counts.begins == 0 && counts.dereferences == 0);
  assert(counts.iterators == 0);

  counts = {};
  match(range) {
    case _ if (cond) => result = 7;
    case [1, 2, 3] => result = 8;
    case _ => result = 9;
  }
  assert(result == 7);
  assert(counts.sizes == 0 && counts.begins == 0 && counts.dereferences == 0);
  assert(counts.iterators == 0);

  counts = {};
  result = match(contiguous) {
    case _ if (cond) => 7;
    case [1, 2, 3] => 8;
    case _ => 9;
  };
  assert(result == 7);
  assert(counts.sizes == 0 && counts.begins == 0 && counts.dereferences == 0);
  assert(counts.iterators == 0);

  std::vector<int> mutable_values{1, 2};
  result = match(mutable_values) {
    case [1, 2] if (mutable_values[0] = 3; false) => 0;
    case [3, 2] => 1;
    case _ => 2;
  };
  assert(result == 1);
  mutable_values = {1, 2, 3};
  result = match(mutable_values) {
    case [1, 2, 3] if (mutable_values[0] = 4; false) => 0;
    case [4, 2, 3] => 1;
    case _ => 2;
  };
  assert(result == 1);
  return 0;
}
