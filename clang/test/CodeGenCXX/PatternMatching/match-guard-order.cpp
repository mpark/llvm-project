// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -std=c++2d \
// RUN:   -fpattern-matching -fcxx-exceptions -O0 -emit-llvm %s -o - | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -std=c++2d \
// RUN:   -fpattern-matching -fcxx-exceptions -O2 -emit-llvm %s -o - | FileCheck %s --check-prefix=OPT

namespace std {
template <class T> struct tuple_size;
template <unsigned I, class T> struct tuple_element;
}

struct ValueItem {
  int id;
  int value;

  template <unsigned I> int get() {
    static_assert(I == 0);
    if (value < 0)
      throw 0;
    return value;
  }
};

struct ReferenceItem {
  int value;

  template <unsigned I> int &get() {
    static_assert(I == 0);
    return value;
  }
};

template <> struct std::tuple_size<ValueItem> {
  static constexpr unsigned value = 1;
};
template <> struct std::tuple_size<ReferenceItem> {
  static constexpr unsigned value = 1;
};
template <unsigned I> struct std::tuple_element<I, ValueItem> {
  using type = int;
};
template <unsigned I> struct std::tuple_element<I, ReferenceItem> {
  using type = int;
};

bool mutate(int &);

// The getter is needed only after the wildcard guard fails.
// CHECK-LABEL: define{{.*}} i32 @{{.*}}use_id
// CHECK: br i1 {{.*}}, label %{{.*}}, label %[[GUARD_FAILED:.*]]
// CHECK: [[GUARD_FAILED]]:
// CHECK: call{{.*}} @{{.*}}ValueItem{{.*}}get
int use_id(ValueItem &item, bool use_id) {
  return match (item) {
    case _ if (use_id) => item.id;
    case [0] => 0;
    case _ => -1;
  };
}

// A reference projection is shared, but a new comparison after the guard
// must read the referred-to value again.
// CHECK-LABEL: define{{.*}} i32 @{{.*}}reference_mutation
// CHECK: call{{.*}} @{{.*}}ReferenceItem{{.*}}get
// CHECK: call{{.*}} i1 @_Z6mutateRi
// CHECK: match.select.guard_failed:
// CHECK: load i32
// CHECK: icmp eq i32 {{.*}}, 2
int reference_mutation(ReferenceItem &item) {
  return match (item) {
    case [1] if (mutate(item.value)) => 1;
    case [2] => 2;
    case _ => 3;
  };
}

// A value projection can still be obtained once and reused after the guard.
// CHECK-LABEL: define{{.*}} i32 @{{.*}}value_mutation
// CHECK: call{{.*}} @{{.*}}ValueItem{{.*}}get
// CHECK-NOT: call{{.*}} @{{.*}}ValueItem{{.*}}get
// CHECK: call{{.*}} i1 @_Z6mutateRi
// CHECK-NOT: call{{.*}} @{{.*}}ValueItem{{.*}}get
// CHECK: ret i32
int value_mutation(ValueItem &item) {
  return match (item) {
    case [1] if (mutate(item.value)) => 1;
    case [2] => 2;
    case _ => 3;
  };
}

// The same ordering applies directly to a scalar subject.
// CHECK-LABEL: define{{.*}} i32 @{{.*}}scalar_mutation
// CHECK: call{{.*}} i1 @_Z6mutateRi
// CHECK: match.select.guard_failed:
// CHECK: load i32
// CHECK: icmp eq i32 {{.*}}, 2
int scalar_mutation(int &value) {
  return match (value) {
    case 1 if (mutate(value)) => 1;
    case 2 => 2;
    case _ => 3;
  };
}

// Each guarded case is emitted once, rather than duplicating the remaining
// cases on both the pattern-failure and guard-failure paths.
// CHECK-LABEL: define{{.*}} i32 @{{.*}}guarded_chain
// CHECK-COUNT-20: call{{.*}} i1 @_Z6mutateRi
// CHECK-NOT: call{{.*}} i1 @_Z6mutateRi
// CHECK: ret i32
int guarded_chain(int &value) {
  return match (value) {
    case 0 if (mutate(value)) => 0;
    case 1 if (mutate(value)) => 1;
    case 2 if (mutate(value)) => 2;
    case 3 if (mutate(value)) => 3;
    case 4 if (mutate(value)) => 4;
    case 5 if (mutate(value)) => 5;
    case 6 if (mutate(value)) => 6;
    case 7 if (mutate(value)) => 7;
    case 8 if (mutate(value)) => 8;
    case 9 if (mutate(value)) => 9;
    case 10 if (mutate(value)) => 10;
    case 11 if (mutate(value)) => 11;
    case 12 if (mutate(value)) => 12;
    case 13 if (mutate(value)) => 13;
    case 14 if (mutate(value)) => 14;
    case 15 if (mutate(value)) => 15;
    case 16 if (mutate(value)) => 16;
    case 17 if (mutate(value)) => 17;
    case 18 if (mutate(value)) => 18;
    case 19 if (mutate(value)) => 19;
    case _ => -1;
  };
}

// Or-pattern alternatives use the same source-case continuation.
// CHECK-LABEL: define{{.*}} i32 @{{.*}}guarded_or_chain
// CHECK-COUNT-16: call{{.*}} i1 @_Z6mutateRi
// CHECK-NOT: call{{.*}} i1 @_Z6mutateRi
// CHECK: ret i32
int guarded_or_chain(int &value) {
  return match (value) {
    case 0 or 1 if (mutate(value)) => 0;
    case 2 or 3 if (mutate(value)) => 1;
    case 4 or 5 if (mutate(value)) => 2;
    case 6 or 7 if (mutate(value)) => 3;
    case 8 or 9 if (mutate(value)) => 4;
    case 10 or 11 if (mutate(value)) => 5;
    case 12 or 13 if (mutate(value)) => 6;
    case 14 or 15 if (mutate(value)) => 7;
    case _ => -1;
  };
}

// OPT-LABEL: define{{.*}} i32 @{{.*}}folded_reference_mutation
// OPT: ret i32 2
int folded_reference_mutation() {
  ReferenceItem item{1};
  return match (item) {
    case [1] if ((item.value = 2, false)) => 1;
    case [2] => 2;
    case _ => 3;
  };
}

// Reusing the value projection keeps its original value despite the guard
// modifying the item.
// OPT-LABEL: define{{.*}} i32 @{{.*}}folded_value_mutation
// OPT: ret i32 3
int folded_value_mutation() {
  ValueItem item{7, 1};
  return match (item) {
    case [1] if ((item.value = 2, false)) => 1;
    case [2] => 2;
    case _ => 3;
  };
}

// A materialized value projection can itself be modified through a binding.
// OPT-LABEL: define{{.*}} i32 @{{.*}}bound_value_mutation
// OPT: ret i32 2
int bound_value_mutation() {
  ValueItem item{7, 1};
  return match (item) {
    case [int &&value] if ((value = 2, false)) => 1;
    case [2] => 2;
    case _ => 3;
  };
}

// A projection reached only after the first test does not dominate the
// continuation when that test fails.
// OPT-LABEL: define{{.*}} i32 @{{.*}}later_projection
// OPT: ret i32 2
int later_projection() {
  ValueItem first{7, 0};
  ValueItem second{8, 2};
  return match (first, second) {
    case [[1], [1]] if (mutate(first.value)) => 1;
    case [_, [2]] => 2;
    case [[2], _] => 3;
    case _ => 0;
  };
}

// A guard in a later row also invalidates implications from an earlier test.
// OPT-LABEL: define{{.*}} i32 @{{.*}}later_guard_mutation
// OPT: ret i32 2
int later_guard_mutation() {
  int first = 1;
  int second = 0;
  return match (first, second) {
    case [1, 1] => 11;
    case _ if ((first = 2, false)) => 12;
    case [2, _] => 2;
    case _ => 0;
  };
}

// A failed guard skips the remaining alternatives of the same source case.
// OPT-LABEL: define{{.*}} i32 @{{.*}}or_guard_mutation
// OPT: ret i32 2
int or_guard_mutation() {
  int value = 1;
  return match (value) {
    case 1 or 3 if ((value = 2, false)) => 1;
    case 2 => 2;
    case _ => 3;
  };
}

// Later guarded cases do not restore constructor implications invalidated by
// the first guard. Both alternatives of the later or-pattern must be tested.
// OPT-LABEL: define{{.*}} i32 @{{.*}}multiple_guard_cases
// OPT: ret i32 34
int multiple_guard_cases() {
  int first = 1;
  int second = 0;
  return match (first, second) {
    case [1, 1] => 11;
    case _ if ((first = 4, false)) => 12;
    case [3, _] or [4, _] if (second == 0) => 34;
    case [4, _] => 4;
    case _ => 0;
  };
}

// A completed or-alternative's failed guard skips the rest of its source case.
// OPT-LABEL: define{{.*}} i32 @{{.*}}completed_or_guard
// OPT: ret i32 3
int completed_or_guard() {
  int first = 0;
  int second = 1;
  return match (first, second) {
    case [int &value, _] or [_, int &value] if (value == 1) => value;
    case _ => 3;
  };
}

// OPT-LABEL: define{{.*}} i32 @{{.*}}folded_use_id
// OPT: ret i32 7
int folded_use_id() {
  ValueItem item{7, -1};
  return use_id(item, true);
}

// The optimizer can combine comparisons of the saved value across the guard.
// CHECK-LABEL: define{{.*}} i32 @{{.*}}by_value_switch
// CHECK: call{{.*}} @{{.*}}ValueItem{{.*}}get
// CHECK-NOT: call{{.*}} @{{.*}}ValueItem{{.*}}get
// CHECK: call{{.*}} i1 @_Z6mutateRi
// CHECK-NOT: call{{.*}} @{{.*}}ValueItem{{.*}}get
// CHECK: ret i32
// OPT-LABEL: define{{.*}} i32 @{{.*}}by_value_switch
// OPT: [[VALUE:%.*]] = load i32
// OPT: switch i32 [[VALUE]]
// OPT-DAG: i32 0, label
// OPT-DAG: i32 7, label
// OPT: call{{.*}} i1 @_Z6mutateRi
// OPT: ret i32
int by_value_switch(ValueItem &item) {
  return match (item) {
    case [0] if (mutate(item.value)) => 42;
    case [1] => 7;
    case [2] => 99;
    case [3] => -3;
    case [4] => 55;
    case [5] => 18;
    case [6] => 77;
    case [7] => 4;
    case _ => 0;
  };
}
