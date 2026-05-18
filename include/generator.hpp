#pragma once

#include <coroutine>
#include <cstdlib>
#include <optional>
#include <utility>

// Minimal Generator<T> in C++20.
//  - Move-only. Owns the coroutine handle.
//  - .next() resumes and returns true if a value was produced.
//  - .value() returns the most recently yielded value.
//  - Unhandled exceptions inside the coroutine call std::terminate()
//    (project is built with -fno-exceptions).
template <typename T> class Generator {
public:
  struct promise_type {
    std::optional<T> current_;

    Generator get_return_object() noexcept {
      return Generator(handle_type::from_promise(*this));
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept { std::terminate(); }

    template <typename U>
    std::suspend_always
    yield_value(U &&v) noexcept(std::is_nothrow_constructible_v<T, U &&>) {
      current_.emplace(std::forward<U>(v));
      return {};
    }
  };

  using handle_type = std::coroutine_handle<promise_type>;

  Generator() noexcept = default;
  explicit Generator(handle_type h) noexcept : h_(h) {}
  Generator(const Generator &) = delete;
  Generator &operator=(const Generator &) = delete;
  Generator(Generator &&o) noexcept : h_(std::exchange(o.h_, {})) {}
  Generator &operator=(Generator &&o) noexcept {
    if (this != &o) {
      if (h_)
        h_.destroy();
      h_ = std::exchange(o.h_, {});
    }
    return *this;
  }
  ~Generator() {
    if (h_)
      h_.destroy();
  }

  // Resume the coroutine. Returns true if a new value was produced, false
  // if the coroutine ran to completion.
  bool next() {
    if (!h_ || h_.done())
      return false;
    h_.resume();
    return h_.promise().current_.has_value() && !h_.done();
  }

  // Access the value yielded by the most recent next() that returned true.
  T &value() & { return *h_.promise().current_; }
  const T &value() const & { return *h_.promise().current_; }
  T &&value() && { return std::move(*h_.promise().current_); }

  // Take ownership: like value() but moves the optional out and clears it,
  // so the next next() call doesn't see a stale yield.
  T take() {
    T v = std::move(*h_.promise().current_);
    h_.promise().current_.reset();
    return v;
  }

  explicit operator bool() const noexcept { return h_ && !h_.done(); }

private:
  handle_type h_{};
};
