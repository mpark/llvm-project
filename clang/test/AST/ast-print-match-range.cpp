// RUN: %clang_cc1 -std=c++2d -fpattern-matching -ast-print %s | FileCheck %s --check-prefix=PRINT
// RUN: %clang_cc1 -std=c++2d -fpattern-matching -ast-dump %s | FileCheck %s --check-prefix=DUMP

int classify(int value) {
  return match (value) {
    case (1) ... (3) => 1;
    case _ => 0;
  };
}

// PRINT: case (1) ... (3) => 1;
// DUMP: RangePattern
// DUMP: ParenExpr
// DUMP: IntegerLiteral {{.*}} 'int' 1
// DUMP: ParenExpr
// DUMP: IntegerLiteral {{.*}} 'int' 3
