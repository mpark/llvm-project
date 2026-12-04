//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

// UNSUPPORTED: c++03, c++11, c++14, c++17, c++20, c++23, c++26

// ADDITIONAL_COMPILE_FLAGS: -fpattern-matching

#include <chrono>
#include <compare>
#include <optional>
#include <string>
#include <variant>

template <class V>
int dependent_missing_alternative(V value) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: { std::string }}}
    case { int number } => number;
  };
}

int instantiate_dependent_missing_alternative() {
  return dependent_missing_alternative(std::variant<int, std::string>(1)); // expected-note {{in instantiation of function template specialization 'dependent_missing_alternative<std::variant<int, std::string>>' requested here}}
}

template <class V>
int dependent_maybe_useful_alternative(V value) {
  return match (value) {
    case { int } => 0;
    case { std::string } => 1;
    case { char character } => static_cast<int>(character);
  };
}

int instantiate_dependent_maybe_useful_alternative() {
  return dependent_maybe_useful_alternative(std::variant<int, std::string>(1));
}

int missing_partial_ordering(std::partial_ordering value) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: std::partial_ordering::unordered}}
    case std::partial_ordering::less => -1;
    case std::partial_ordering::equivalent => 0;
    case std::partial_ordering::greater => 1;
  };
}

int partial_ordering_patterns_on_integer_comparison() {
  return match (1 <=> 2) { // expected-error {{match expression is not exhaustive; example of a missing case: std::strong_ordering::less (subject type 'const std::strong_ordering')}}
    case std::partial_ordering::less => -1;
    case std::partial_ordering::equivalent => 0;
    case std::partial_ordering::greater => 1;
    case std::partial_ordering::unordered => 2;
  };
}

int weak_ordering_patterns_on_strong_ordering(std::strong_ordering value) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: std::strong_ordering::less (subject type 'std::strong_ordering')}}
    case std::weak_ordering::less => -1;
    case std::weak_ordering::equivalent => 0;
    case std::weak_ordering::greater => 1;
  };
}

int mixed_ordering_categories(std::strong_ordering value) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: std::strong_ordering::less (subject type 'std::strong_ordering')}}
    case std::partial_ordering::less => -1;
    case std::strong_ordering::equal => 0;
    case std::strong_ordering::greater => 1;
  };
}

int partially_covered_strong_ordering(std::strong_ordering value) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: std::strong_ordering::greater}}
    case std::strong_ordering::less => -1;
    case std::strong_ordering::equal => 0;
    case std::partial_ordering::greater => 1;
  };
}

struct ReflectedChoice {
  unsigned value;
};

consteval std::alternative_info reflected_choice_state(unsigned value) {
  return std::meta::reflect_constant(ReflectedChoice{value});
}

template <>
struct std::alternative_traits<ReflectedChoice> {
  static constexpr alternative_info alternatives[] = {
      reflected_choice_state(0), reflected_choice_state(1),
      reflected_choice_state(2)};
  static constexpr bool has_residual_states = false;

  static constexpr unsigned index(ReflectedChoice value) noexcept {
    return value.value;
  }
};

int missing_anonymous_reflected_state(ReflectedChoice value) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: ReflectedChoice{2}}}
    case ReflectedChoice{0} => 0;
    case ReflectedChoice{1} => 1;
  };
}

struct UnsignedValueChoice {
  unsigned value;
};

consteval std::alternative_info unsigned_choice_state(unsigned value) {
  return std::meta::reflect_constant(value);
}

template <>
struct std::alternative_traits<UnsignedValueChoice> {
  static constexpr alternative_info alternatives[] = {unsigned_choice_state(1),
                                                       unsigned_choice_state(2)};
  static constexpr bool has_residual_states = false;

  static constexpr unsigned index(UnsignedValueChoice value) noexcept {
    return value.value - 1;
  }
};

int missing_anonymous_unsigned_state(UnsignedValueChoice value) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: 2U}}
    case 1U => 0;
  };
}

struct NamedChoice {
  unsigned value;
};

inline constexpr NamedChoice NamedFirst{0};
inline constexpr NamedChoice NamedSecond{1};

consteval std::alternative_info named_choice_state(bool second) {
  return second ? ^^NamedSecond : ^^NamedFirst;
}

template <>
struct std::alternative_traits<NamedChoice> {
  static constexpr alternative_info alternatives[] = {named_choice_state(false),
                                                       named_choice_state(true)};
  static constexpr bool has_residual_states = false;

  static constexpr unsigned index(NamedChoice value) noexcept {
    return value.value;
  }
};

int missing_named_state_from_helper(NamedChoice value) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: NamedSecond}}
    case NamedChoice{0} => 0;
  };
}

int duplicate_strong_ordering_alias(std::strong_ordering value) {
  return match (value) {
    case std::strong_ordering::less => -1;
    case std::strong_ordering::equal => 0;
    case std::strong_ordering::equivalent => 0; // expected-warning {{match case is redundant}}
    case std::strong_ordering::greater => 1;
  };
}

int duplicate_weekday_alias(std::chrono::weekday value) {
  return match (value) {
    case std::chrono::Sunday => 0;
    case std::chrono::weekday{7} => 1; // expected-warning {{match case is redundant}}
    case _ => 2;
  };
}

int duplicate_optional_empty_state(std::optional<int> value) {
  return match (value) {
    case std::nullopt => 0;
    case {} => 1; // expected-warning {{match case is redundant}}
    case { int number } => number;
  };
}

struct SelectorBase {};
struct SelectorDerived : SelectorBase {};

int alternative_type_selector_remains_exact(
    std::variant<SelectorDerived, int> value) {
  return match (value) {
    case { SelectorBase: _ } => 1; // expected-error {{braced alternative pattern does not match any projectable state}}
    case { _ } => 0;
  };
}

int opaque_pattern_after_complete_optional_coverage(std::optional<int> value) {
  return match (value) {
    case { auto number } => number;
    case {} => -1;
    case 0 => 0; // expected-warning {{match case is redundant}}
  };
}

int missing_month(std::chrono::month value) {
  return match (value) { // expected-error {{match expression is not exhaustive}}
    case std::chrono::January => 1;
    case std::chrono::February => 2;
    case std::chrono::March => 3;
    case std::chrono::April => 4;
    case std::chrono::May => 5;
    case std::chrono::June => 6;
    case std::chrono::July => 7;
    case std::chrono::August => 8;
    case std::chrono::September => 9;
    case std::chrono::October => 10;
    case std::chrono::November => 11;
  };
}
