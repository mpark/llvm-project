#ifndef CLANG_TEST_STD_RANGES_H
#define CLANG_TEST_STD_RANGES_H

namespace std {
template <class T> struct tuple_size;
template <__SIZE_TYPE__ I, class T> struct tuple_element;

namespace ranges {
template <class T> using range_difference_t = __PTRDIFF_TYPE__;

template <class T>
concept random_access_range = requires(T &value) {
  value.begin() + 1;
  *(value.begin() + 1);
};

template <class T>
concept sized_range = requires(T &value) { value.size(); };

template <class T>
concept contiguous_range = random_access_range<T> && requires(T &value) {
  requires __is_pointer(decltype(value.begin()));
};

struct Size {
  template <class T> constexpr auto operator()(T &value) const {
    return value.size();
  }
};
struct Begin {
  template <class T> constexpr auto operator()(T &value) const {
    return value.begin();
  }
};
inline constexpr Size size;
inline constexpr Begin begin;
}
}

#endif
