// RUN: %clang_cc1 -std=c++2d -fsyntax-only -fpattern-matching -verify %s

void missing_upper(int value) {
  (void)match(value, case 1 ...); // expected-error {{expected expression}}
}

void chained_range(int value) {
  (void)match(value, case 1 ... 3 ... 5); // expected-error {{expected ')'}} expected-note {{to match this '('}}
}

void nonexpression_lower(int value) {
  (void)match(value, case _ ... 3); // expected-error {{expected ')'}} expected-note {{to match this '('}}
}

void parenthesized_nonexpression_lower(int value) {
  (void)match(value, case (_) ... 3); // expected-error {{expected expression}}
}

void parenthesized_chained_range(int value) {
  (void)match(value, case (1 ... 3) ... 5); // expected-error {{expected expression}}
}

void adjacent_tokens(int value) {
  (void)match(value, case 1...3); // expected-error {{invalid suffix}}
}

template <int... Values>
void unexpanded_range_endpoints(int value) {
  (void)match(value, case Values ...); // expected-error {{pack expansion must appear directly within a decomposition pattern}}
  (void)match(value, case Values ... 3); // expected-error {{expression contains unexpanded parameter pack 'Values'}}
  (void)match(value, case 0 ... Values); // expected-error {{expression contains unexpanded parameter pack 'Values'}}
  (void)match(value, case (Values) ... 3); // expected-error {{expression contains unexpanded parameter pack 'Values'}}
  (void)match(value, case 0 ... (Values)); // expected-error {{expression contains unexpanded parameter pack 'Values'}}
}

template <int... Values>
void misplaced_expression_packs(int value) {
  match (value) {
    case Values... => ; // expected-error {{pack expansion must appear directly within a decomposition pattern}}
    case _ => ;
  }
  (void)match(value, case Values... if (true)); // expected-error {{pack expansion must appear directly within a decomposition pattern}}
  (void)match(value, case { Values... }); // expected-error {{pack expansion must appear directly within a decomposition pattern}}
  (void)match(value, case Values... or 0); // expected-error {{pack expansion must appear directly within a decomposition pattern}}
  if (case Values... = value) {} // expected-error {{pack expansion must appear directly within a decomposition pattern}}
}

template <int... Values>
void pack_size_endpoint(int value) {
  (void)match(value, case 0 ... static_cast<int>(sizeof...(Values)));
}

template void pack_size_endpoint<1, 2>(int);
