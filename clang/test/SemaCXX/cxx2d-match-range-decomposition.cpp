// RUN: %clang_cc1 -std=c++2d -fpattern-matching -fsyntax-only -verify %s

#include "Inputs/std-ranges.h"

class Range {
  const int *data;
  __SIZE_TYPE__ count;

public:
  constexpr Range(const int *data, __SIZE_TYPE__ count)
      : data(data), count(count) {}
  constexpr const int *begin() const { return data; }
  constexpr __SIZE_TYPE__ size() const { return count; }
};

constexpr int values[] = {1, 2, 3};
static_assert(match(Range(values, 2), case [1, 2]));
static_assert(!match(Range(values, 1), case [1, 2]));
static_assert(!match(Range(values, 3), case [1, 2]));
static_assert(match(Range(values, 0), case []));
static_assert(!match(Range(values, 1), case []));
static_assert(match(Range(values, 0), case [... ]));
static_assert(match(Range(values, 3), case [1, ...]));
static_assert(match(Range(values, 3), case [..., 3]));
static_assert(match(Range(values, 3), case [1, ..., 3]));
static_assert(!match(Range(values, 1), case [1, ..., 1]));
static_assert(match(Range(values, 3), case [1, 2 ... 4, 3]));

constexpr int ends(Range value) {
  return match (value) {
    case [auto first, ..., auto last] => first + last;
    case _ => -1;
  };
}
static_assert(ends(Range(values, 3)) == 4);
static_assert(ends(Range(values, 1)) == -1);

int not_exhaustive(Range value) {
  return match (value) { // expected-error {{not exhaustive}}
    case [auto first, auto second] => first + second;
  };
}

int duplicate(Range value) {
  return match (value) {
    case [1] => 1;
    case [1] => 2; // expected-warning {{redundant}}
    case [1, 2] => 3;
    case _ => 0;
  };
}

constexpr int any_length(Range value) {
  return match (value) {
    case [...] => 42;
  };
}
static_assert(any_length(Range(values, 0)) == 42);
static_assert(any_length(Range(values, 3)) == 42);

constexpr int empty_or_nonempty(Range value) {
  return match (value) {
    case [] => 0;
    case [_, ...] => 1;
  };
}
static_assert(empty_or_nonempty(Range(values, 0)) == 0);
static_assert(empty_or_nonempty(Range(values, 3)) == 1);

int covered_by_prefix(Range value) {
  return match (value) {
    case [1, ...] => 1;
    case [1, 2] => 2; // expected-warning {{redundant}}
    case _ => 0;
  };
}

void covered_instantiation(Range value) {
  match (value) {
    case [_, ...] => ;
    case [auto element] => static_assert(false); // expected-warning {{redundant}}
    case [] => ;
  }
}

void declaration_pack(Range value) {
  match(value, case [auto ...xs]); // expected-error {{statically known number of elements}}
}

// Arrays and tuple-like subjects keep their statically checked arity.
static_assert(match(values, case [1, 2, 3]));
void array_arity() {
  match(values, case [1, 2]); // expected-error {{binds to 3 elements}}
}

struct TupleRange {
  const int *begin() const { return values; }
  constexpr __SIZE_TYPE__ size() const { return 3; }
  template <__SIZE_TYPE__ I> constexpr int get() const { return 10 + I; }
};
template <> struct std::tuple_size<TupleRange> {
  static constexpr __SIZE_TYPE__ value = 2;
};
template <__SIZE_TYPE__ I> struct std::tuple_element<I, TupleRange> {
  using type = int;
};
static_assert(match(TupleRange{}, case [10, 11]));

void tuple_arity(TupleRange value) {
  match(value, case [10, 11, 12]); // expected-error {{binds to 2 elements}}
}

struct RangeWithEmptyTupleSize : Range {
  using Range::Range;
};
template <> struct std::tuple_size<RangeWithEmptyTupleSize> {};
static_assert(match(RangeWithEmptyTupleSize(values, 3), case [1, 2, 3]));
