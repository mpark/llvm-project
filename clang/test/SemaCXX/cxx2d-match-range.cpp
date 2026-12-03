// RUN: %clang_cc1 -std=c++2d -fsyntax-only -fpattern-matching -verify %s

constexpr int classify(int value) {
  return match (value) {
    case 1 ... 3 => 1;
    case 5 ... 7 => 2;
    case _ => 0;
  };
}

static_assert(classify(0) == 0);
static_assert(classify(1) == 1);
static_assert(classify(3) == 1);
static_assert(classify(4) == 0);
static_assert(classify(5) == 2);
static_assert(classify(7) == 2);
static_assert(classify(8) == 0);

constexpr bool parenthesized_bounds(int value) {
  return match(value, case (1) ... (3) or (5 ... 7));
}

static_assert(parenthesized_bounds(1));
static_assert(parenthesized_bounds(7));
static_assert(!parenthesized_bounds(4));
static_assert(match(2, case ((1)) ... ((3))));
static_assert(!match(4, case ((1)) ... ((3))));
static_assert(!match(2, case 3 ... 1));
static_assert(!match(short{2}, case 40000LL ... 50000LL));

constexpr bool condition(int value) {
  if (case 1 ... 3 = value)
    return true;
  return false;
}

static_assert(condition(2));
static_assert(!condition(4));

constexpr int bound() { return 3; }
static_assert(match(2, case 1 + 1 ... bound()));
static_assert(match(2, case 1L ... 3LL));
static_assert(match(2L, case 1 ... 3));
static_assert(!match(-1u, case 0u ... 3u));

constexpr int clipped_bounds(short value) {
  return match (value) {
    case -100000L ... 100000L => 1;
  };
}

static_assert(clipped_bounds(-32768) == 1);
static_assert(clipped_bounds(32767) == 1);

enum class Level : unsigned { none, low, medium, high, last = 7 };

constexpr bool operator<=(Level, Level) { return false; }

constexpr int enum_range(Level value) {
  return match (value) {
    case Level::none => 0;
    case Level::low ... Level::last => 1;
  };
}

static_assert(enum_range(Level::none) == 0);
static_assert(enum_range(Level::medium) == 1);
static_assert(enum_range(Level::last) == 1);

constexpr bool bool_range(bool value) {
  return match (value) {
    case false ... true => true;
  };
}

static_assert(bool_range(false));
static_assert(bool_range(true));

constexpr int bool_product(bool first, bool second) {
  return match (first, second) {
    case [false ... true, false] => 0;
    case [false ... true, true] => 1;
  };
}

static_assert(bool_product(false, false) == 0);
static_assert(bool_product(true, false) == 0);
static_assert(bool_product(false, true) == 1);
static_assert(bool_product(true, true) == 1);

constexpr bool intersection(int value) {
  return match(value, case 1 ... 5 and 3 ... 7);
}

static_assert(!intersection(2));
static_assert(intersection(3));
static_assert(intersection(5));
static_assert(!intersection(6));

constexpr int overlapping(int value) {
  return match (value) {
    case 1 ... 5 => 1;
    case 3 ... 4 => 2; // expected-warning {{match case is redundant}}
    case 4 ... 8 => 3;
    case _ => 4;
  };
}

static_assert(overlapping(4) == 1);
static_assert(overlapping(6) == 3);

int covered_by_union(int value) {
  return match (value) {
    case 1 ... 3 => 1;
    case 4 ... 6 => 2;
    case 1 ... 6 => 3; // expected-warning {{match case is redundant}}
    case 2 => 4; // expected-warning {{match case is redundant}}
    case _ => 0;
  };
}

int reversed(int value) {
  return match (value) {
    case 3 ... 1 => 1; // expected-warning {{match case is redundant}}
    case _ => 0;
  };
}

int outside_domain(short value) {
  return match (value) {
    case 40000 ... 50000 => 1; // expected-warning {{match case is redundant}}
    case _ => 0;
  };
}

int redundant_or(int value) {
  return match (value) {
    case 1 ... 5 => 1;
    case 3 ... 4 or 6 ... 7 => 2; // expected-warning {{or-pattern alternative is redundant}}
    case _ => 0;
  };
}

constexpr int full_signed_domain(int value) {
  return match (value) {
    case (-2147483647 - 1) ... 2147483647 => 1;
  };
}

static_assert(full_signed_domain(-2147483647 - 1) == 1);
static_assert(full_signed_domain(2147483647) == 1);

constexpr int full_unsigned_domain(unsigned value) {
  return match (value) {
    case 0u ... ~0u => 1;
  };
}

static_assert(full_unsigned_domain(0) == 1);
static_assert(full_unsigned_domain(~0u) == 1);

constexpr int short_domain(short value) {
  return match (value) {
    case -32768 ... -1 => 1;
    case 0 ... 32767 => 2;
  };
}

static_assert(short_domain(-32768) == 1);
static_assert(short_domain(-1) == 1);
static_assert(short_domain(0) == 2);
static_assert(short_domain(32767) == 2);

constexpr __int128 wide_min = -(__int128(1) << 126) * 2;
constexpr __int128 wide_max = -(wide_min + 1);

constexpr int wide_domain(__int128 value) {
  return match (value) {
    case wide_min ... wide_max => 1;
  };
}

static_assert(wide_domain(wide_min) == 1);
static_assert(wide_domain(wide_max) == 1);

template<int Lower, int Upper>
constexpr bool dependent_bounds(int value) {
  return match(value, case Lower ... Upper);
}

static_assert(dependent_bounds<1, 3>(1));
static_assert(dependent_bounds<1, 3>(3));
static_assert(!dependent_bounds<1, 3>(4));

template<int Value>
constexpr int constant_selection() {
  return match constexpr (Value) {
    case 1 ... 3 => 1;
    case _ => 0;
  };
}

static_assert(constant_selection<2>() == 1);
static_assert(constant_selection<4>() == 0);

constexpr int guard_barrier() {
  int value = 2;
  return match (value) {
    case 1 ... 3 if ((value = 4, false)) => 1;
    case 4 ... 5 => 2;
    case _ => 0;
  };
}

static_assert(guard_barrier() == 2);

bool invalid_subject(float value) {
  return match(value, case 1 ... 3); // expected-error {{range pattern subject must have integral or enumeration type}}
}

bool invalid_endpoint(int value) {
  return match(value, case 1.0 ... 3); // expected-error {{range pattern endpoint must have integral or enumeration type}}
}

bool mismatched_bool(bool value) {
  return match(value, case 0 ... 1); // expected-error {{invalid operands to binary expression}}
}

bool mismatched_enum(Level value) {
  return match(value, case 0 ... 7); // expected-error {{invalid operands to binary expression}} expected-note {{no implicit conversion for scoped enum}}
}

bool narrowing(unsigned value) {
  return match(value, case -1 ... 3); // expected-error {{cannot be narrowed}}
}

int runtime_endpoint(); // expected-note {{declared here}}

bool nonconstant_endpoint(int value) {
  return match(value, case runtime_endpoint() ... 3); // expected-error {{constant expression}} expected-note {{non-constexpr function}}
}

int incomplete(int value) {
  return match (value) { // expected-error {{match expression is not exhaustive}}
    case 1 ... 3 => 1;
  };
}
