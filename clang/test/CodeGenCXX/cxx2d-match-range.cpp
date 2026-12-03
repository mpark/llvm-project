// RUN: %clang_cc1 -std=c++2d -fpattern-matching -triple x86_64-unknown-linux-gnu -emit-llvm -o - %s | FileCheck %s

// CHECK-LABEL: define {{.*}} @_Z8in_rangei(
// CHECK: sub i32 {{.*}}, 1
// CHECK: icmp ule i32 {{.*}}, 2
bool in_range(int value) {
  return match(value, case 1 ... 3);
}

// CHECK-LABEL: define {{.*}} @_Z14volatile_rangeRVi(
// CHECK: load volatile i32
// CHECK-NOT: load volatile
// CHECK: sub i32 {{.*}}, -3
// CHECK: icmp ule i32 {{.*}}, 6
// CHECK-NOT: load volatile
// CHECK: ret i1
bool volatile_range(volatile int& value) {
  return match(value, case -3 ... 3);
}

// CHECK-LABEL: define {{.*}} @_Z11short_ranges(
// CHECK: sext i16 {{.*}} to i32
// CHECK: sub i32 {{.*}}, 1
// CHECK: icmp ule i32 {{.*}}, 2
bool short_range(short value) {
  return match(value, case 1 ... 3);
}
