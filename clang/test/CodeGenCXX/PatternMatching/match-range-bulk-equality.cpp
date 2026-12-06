// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -std=c++2d \
// RUN:   -fpattern-matching -O0 -emit-llvm %s -o - | FileCheck %s
// RUN: %clang_cc1 -triple powerpc64-unknown-linux-gnu -std=c++2d \
// RUN:   -fpattern-matching -O0 -emit-llvm %s -o - | FileCheck %s
// RUN: %clang_cc1 -triple i386-unknown-linux-gnu -std=c++2d \
// RUN:   -fpattern-matching -O0 -emit-llvm %s -o - | FileCheck %s --check-prefix=PTR32
// RUN: %clang_cc1 -triple amdgcn-amd-amdhsa -std=c++2d \
// RUN:   -fpattern-matching -O0 -emit-llvm %s -o - | FileCheck %s --check-prefix=AS
// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -std=c++2d \
// RUN:   -fpattern-matching -O2 -emit-llvm %s -o - | FileCheck %s --check-prefix=OPT

#include "../../SemaCXX/Inputs/std-ranges.h"

template <class T> struct Range {
  T *data;
  __SIZE_TYPE__ count;
  T *begin() const { return data; }
  __SIZE_TYPE__ size() const { return count; }
};

// CHECK-DAG: private unnamed_addr constant [2 x i8] c"de"
// CHECK-DAG: private unnamed_addr constant [2 x i8] c"yz"
// CHECK-DAG: private unnamed_addr constant [4 x i8] c"wert"
// CHECK-DAG: private unnamed_addr constant [3 x i32] [i32 1, i32 -2, i32 3]
// CHECK-DAG: private unnamed_addr constant [3 x i16] [i16 1, i16 2, i16 3]
// AS: private unnamed_addr addrspace(4) constant [2 x i8] c"de"

// Shared prefix tests remain switches. Unshared suffixes use memcmp.
// CHECK-LABEL: define{{.*}} i32 @_Z5wordsRK5RangeIcE(
// CHECK: switch i32 %match.value
// CHECK: switch i32 %match.value
// CHECK: call{{.*}} i32 @memcmp({{.*}}i64{{.*}} 2)
// CHECK: call{{.*}} i32 @memcmp({{.*}}i64{{.*}} 2)
// CHECK: call{{.*}} i32 @memcmp({{.*}}i64{{.*}} 4)
// OPT-LABEL: define{{.*}} i32 @_Z5wordsRK5RangeIcE(
// OPT-NOT: @memcmp
// OPT-NOT: @bcmp
// OPT: load i16
// OPT: load i32
// OPT-NOT: @memcmp
// OPT-NOT: @bcmp
// OPT: ret i32
// PTR32-LABEL: define{{.*}} i32 @_Z5wordsRK5RangeIcE(
// PTR32: call{{.*}} i32 @memcmp({{.*}}i32{{.*}} 2)
// AS-LABEL: define{{.*}} i32 @_Z5wordsRK5RangeIcE(
// AS: call{{.*}} i32 @memcmp(ptr {{.*}}, ptr addrspacecast (ptr addrspace(4) @{{.*}} to ptr), i64 2)
int words(const Range<char> &value) {
  return match(value) {
    case ['a', 'b', 'c', 'd', 'e'] => 1;
    case ['a', 'b', 'x', 'y', 'z'] => 2;
    case ['q', 'w', 'e', 'r', 't'] => 3;
    case _ => 0;
  };
}

// CHECK-LABEL: define{{.*}} i1 @_Z8integersRK5RangeIiE(
// CHECK: call{{.*}} i32 @memcmp({{.*}}i64{{.*}} 12)
bool integers(const Range<int> &value) {
  return match(value, case [1, -2, 3]);
}

// The constants use the element type, not the promoted comparison type.
// CHECK-LABEL: define{{.*}} i1 @_Z8promotedRK5RangeIsE(
// CHECK: call{{.*}} i32 @memcmp({{.*}}i64{{.*}} 6)
bool promoted(const Range<short> &value) {
  return match(value, case [1, 2, 3]);
}

enum class Byte : unsigned char { A = 1, B = 2, C = 3 };

// CHECK-LABEL: define{{.*}} i1 @_Z12enumerationsRK5RangeI4ByteE(
// CHECK: call{{.*}} i32 @memcmp({{.*}}i64{{.*}} 3)
bool enumerations(const Range<Byte> &value) {
  return match(value, case [Byte::A, Byte::B, Byte::C]);
}

// CHECK-LABEL: define{{.*}} i1 @_Z6suffixRK5RangeIiE(
// CHECK: sub i64
// CHECK: call{{.*}} i32 @memcmp({{.*}}i64{{.*}} 12)
bool suffix(const Range<int> &value) {
  return match(value, case [..., 1, 2, 3]);
}

// A constant outside the element's range must not be truncated.
// CHECK-LABEL: define{{.*}} i1 @_Z10outofrangeRK5RangeIhE(
// CHECK-NOT: @memcmp
// CHECK: icmp eq i64
// CHECK-NOT: @memcmp
// CHECK: ret i1
bool outofrange(const Range<unsigned char> &value) {
  return match(value, case [-1LL, 2]);
}

// CHECK-LABEL: define{{.*}} i1 @_Z8floatingRK5RangeIfE(
// CHECK-NOT: @memcmp
// CHECK: fcmp oeq float
// CHECK-NOT: @memcmp
// CHECK: ret i1
bool floating(const Range<float> &value) {
  return match(value, case [0.0f, 1.0f]);
}

// CHECK-LABEL: define{{.*}} i1 @_Z9volatilesRK5RangeIViE(
// CHECK-NOT: @memcmp
// CHECK: load volatile i32
// CHECK-NOT: @memcmp
// CHECK: ret i1
bool volatiles(const Range<volatile int> &value) {
  return match(value, case [1, 2]);
}

struct Value {
  int number;
  friend bool operator==(const Value &, const Value &);
};
constexpr Value one{1}, two{2};

// CHECK-LABEL: define{{.*}} i1 @_Z7objectsRK5RangeI5ValueE(
// CHECK-NOT: @memcmp
// CHECK: call{{.*}} i1 @_ZeqRK5ValueS1_
// CHECK-NOT: @memcmp
// CHECK: ret i1
bool objects(const Range<Value> &value) {
  return match(value, case [one, two]);
}

struct Iterator {
  Iterator operator+(__PTRDIFF_TYPE__) const;
  const int &operator*() const;
};
struct NonContiguousRange {
  Iterator begin() const;
  __SIZE_TYPE__ size() const;
};

// CHECK-LABEL: define{{.*}} i1 @_Z13noncontiguousRK18NonContiguousRange(
// CHECK-NOT: @memcmp
// CHECK: call{{.*}} @_ZNK8IteratorplEl
// CHECK-NOT: @memcmp
// CHECK: ret i1
bool noncontiguous(const NonContiguousRange &value) {
  return match(value, case [1, 2, 3]);
}

bool guard();

// CHECK-LABEL: define{{.*}} i32 @_Z7guardedRK5RangeIiE(
// CHECK: call{{.*}} i1 @_Z5guardv()
// CHECK: call{{.*}} @_ZNKSt6ranges4SizeclIK5RangeIiEEEDaRT_
// CHECK: call{{.*}} i32 @memcmp
int guarded(const Range<int> &value) {
  return match(value) {
    case _ if (guard()) => 0;
    case [1, 2, 3] => 1;
    case _ => 2;
  };
}
