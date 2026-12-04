// RUN: %clang_cc1 -std=c++2d -fsyntax-only -fpattern-matching %s -verify

struct State {
  unsigned value;
};

inline constexpr State Before{0};
inline constexpr State After{1};

namespace std {
template<class T>
struct alternative_traits;

struct alternative_info {
  decltype(^^int) info;
  bool empty = false;

  consteval alternative_info(decltype(^^int)) : info(^^After) {}
};
}

template<>
struct std::alternative_traits<State> {
  static constexpr alternative_info alternatives[] = {^^Before};
  static constexpr bool has_residual_states = false;

  static constexpr unsigned index(State) noexcept { return 0; }
};

int descriptor_can_change_its_reflected_argument(State value, bool cond) {
  return match (value) { // expected-error {{match expression is not exhaustive; example of a missing case: After}}
    case _ if (cond) => 0;
  };
}
