// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -std=c++2d \
// RUN:   -fpattern-matching -O0 -emit-llvm %s -o - | FileCheck %s

#include "../../SemaCXX/Inputs/std-ranges.h"

struct Range {
  const int *begin() const;
  __SIZE_TYPE__ size() const;
};

// Length tests group before element access. Element values then use the same
// switch grouping as array and tuple decomposition.
// CHECK-LABEL: define{{.*}} i32 @_Z8dispatchRK5Range(
// CHECK: call{{.*}} @_ZNKSt6ranges4SizeclIK5RangeEEDaRT_
// CHECK: switch i64 %match.value
// CHECK-DAG: i64 2, label %{{.*}}
// CHECK-DAG: i64 3, label %{{.*}}
// CHECK: call{{.*}} @_ZNKSt6ranges5BeginclIK5RangeEEDaRT_
// CHECK: switch i32 %match.value
// CHECK-DAG: i32 1, label %{{.*}}
// CHECK-DAG: i32 2, label %{{.*}}
// CHECK-DAG: i32 3, label %{{.*}}
int dispatch(const Range &value) {
  return match (value) {
    case [1, 10] => 1;
    case [2, 20] => 2;
    case [3, 30] => 3;
    case [1, 11, 100] => 4;
    case [2, 21, 200] => 5;
    case _ => 0;
  };
}

// Identical minimum-length tests also share element dispatch.
// CHECK-LABEL: define{{.*}} i32 @_Z6prefixRK5Range(
// CHECK: call{{.*}} @_ZNKSt6ranges4SizeclIK5RangeEEDaRT_
// CHECK: icmp uge i64
// CHECK-NOT: call{{.*}} @_ZNKSt6ranges4SizeclIK5RangeEEDaRT_
// CHECK: call{{.*}} @_ZNKSt6ranges5BeginclIK5RangeEEDaRT_
// CHECK: switch i32 %match.value
// CHECK-DAG: i32 1, label %{{.*}}
// CHECK-DAG: i32 2, label %{{.*}}
// CHECK-DAG: i32 3, label %{{.*}}
// CHECK-NOT: icmp uge i64
// CHECK: ret i32
int prefix(const Range &value) {
  return match(value) {
    case [1, ...] => 1;
    case [2, ...] => 2;
    case [3, ...] => 3;
    case _ => 0;
  };
}

bool guard();

// CHECK-LABEL: define{{.*}} i32 @_Z7guardedRK5Range(
// CHECK: call{{.*}} @_Z5guardv
// CHECK: call{{.*}} @_ZNKSt6ranges4SizeclIK5RangeEEDaRT_
// CHECK: call{{.*}} @_ZNKSt6ranges5BeginclIK5RangeEEDaRT_
int guarded(const Range &value) {
  return match (value) {
    case _ if (guard()) => 0;
    case [1] => 1;
    case _ => 2;
  };
}

// A wildcard element does not require obtaining an iterator.
// CHECK-LABEL: define{{.*}} i1 @_Z11length_onlyRK5Range(
// CHECK: call{{.*}} @_ZNKSt6ranges4SizeclIK5RangeEEDaRT_
// CHECK-NOT: call{{.*}} Begin
// CHECK: ret i1
bool length_only(const Range &value) { return match(value, case [_]); }

struct Iterator {
  Iterator operator+(__PTRDIFF_TYPE__) const;
  const int &operator*() const;
  ~Iterator();
};

struct IteratorRange {
  Iterator begin() const;
  __SIZE_TYPE__ size() const;
};

// The iterator is destroyed only if its case needed it.
// CHECK-LABEL: define{{.*}} i32 @_Z16guarded_iteratorRK13IteratorRange(
// CHECK: store i1 false, ptr %cleanup.cond
// CHECK: call{{.*}} @_Z5guardv
// CHECK: call{{.*}} @_ZNKSt6ranges5BeginclIK13IteratorRangeEEDaRT_
// CHECK: store i1 true, ptr %cleanup.cond
// CHECK: %cleanup.is_active{{.*}} = load i1, ptr %cleanup.cond
// CHECK: br i1 %cleanup.is_active{{.*}}, label %cleanup.action
// CHECK: call{{.*}} @_ZN8IteratorD1Ev
int guarded_iterator(const IteratorRange &value) {
  return match(value) {
    case _ if (guard()) => 0;
    case [1] => 1;
    case _ => 2;
  };
}
