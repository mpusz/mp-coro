// The MIT License (MIT)
//
// Copyright (c) 2026 Mateusz Pusz
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#pragma once

// `inplace_stop_source`, `inplace_stop_token` and `inplace_stop_callback` as specified by C++26
// ([stoptoken.inplace], P2300R10). None of them allocates: the source holds the state, a token is one
// pointer to the source, and every callback is an intrusive list node that lives in the callback object.
// Unlike `std::stop_token`, copying a token touches no reference count.
//
// When the standard library provides them (`__cpp_lib_senders`), the standard types are used instead.
// libstdc++ 15 and 16 and libc++ 23 do not provide them yet. Otherwise, when stdexec is on the include path, its types
// are used (`MP_CORO_STDEXEC_STOP_TOKEN` is then 1), so that a task and stdexec's algorithms share one token type and
// no stop request has to be forwarded between two implementations. Every translation unit of a program must make the
// same choice: the include path decides it, and `MP_CORO_NO_STDEXEC_STOP_TOKEN` forces this header's own types.

#include <version>

#if !defined(__cpp_lib_senders) && !defined(MP_CORO_NO_STDEXEC_STOP_TOKEN) && __has_include(<stdexec/stop_token.hpp>)
#define MP_CORO_STDEXEC_STOP_TOKEN 1
#else
#define MP_CORO_STDEXEC_STOP_TOKEN 0
#endif

#if defined(__cpp_lib_senders)

#include <stop_token>

namespace mp_coro {

using std::inplace_stop_callback;
using std::inplace_stop_source;
using std::inplace_stop_token;

}  // namespace mp_coro

#elif MP_CORO_STDEXEC_STOP_TOKEN

#include <stdexec/stop_token.hpp>

namespace mp_coro {

using stdexec::inplace_stop_callback;
using stdexec::inplace_stop_source;
using stdexec::inplace_stop_token;

}  // namespace mp_coro

#else

#include <atomic>
#include <cassert>
#include <concepts>
#include <cstdint>
#include <thread>
#include <utility>

namespace mp_coro {

class inplace_stop_source;
class inplace_stop_token;
template<typename CallbackFn>
class inplace_stop_callback;

namespace detail {

class inplace_stop_callback_base {
  friend inplace_stop_source;

  void (*execute_fn_)(inplace_stop_callback_base*) noexcept;
  inplace_stop_callback_base* next_ = nullptr;
  inplace_stop_callback_base** prev_ptr_ = nullptr;  // null once `request_stop()` took it off the list
  bool* removed_during_callback_ = nullptr;
  std::atomic<bool> callback_completed_{false};

protected:
  const inplace_stop_source* source_;

  inplace_stop_callback_base(const inplace_stop_source* source,
                             void (*execute_fn)(inplace_stop_callback_base*) noexcept) noexcept :
      execute_fn_(execute_fn), source_(source)
  {
  }

  void execute() noexcept { execute_fn_(this); }
  void register_callback() noexcept;
};

}  // namespace detail

class inplace_stop_source {
public:
  inplace_stop_source() noexcept = default;
  ~inplace_stop_source() { assert(callbacks_ == nullptr && "a callback outlived its inplace_stop_source"); }

  inplace_stop_source(inplace_stop_source&&) = delete;

  [[nodiscard]] constexpr inplace_stop_token get_token() const noexcept;
  [[nodiscard]] static constexpr bool stop_possible() noexcept { return true; }
  [[nodiscard]] bool stop_requested() const noexcept
  {
    return (state_.load(std::memory_order_acquire) & stop_requested_flag) != 0;
  }

  /// Runs every registered callback on this thread (once only); returns false if a stop was already requested.
  bool request_stop() noexcept
  {
    if (!try_lock_unless_stop_requested(true)) return false;
    notifying_thread_ = std::this_thread::get_id();

    // the lock is held at the top of the loop and released while each callback runs
    while (callbacks_ != nullptr) {
      auto* cb = callbacks_;
      cb->prev_ptr_ = nullptr;
      callbacks_ = cb->next_;
      if (callbacks_ != nullptr) callbacks_->prev_ptr_ = &callbacks_;
      unlock(stop_requested_flag);

      // the callback may destroy its own `inplace_stop_callback`, so it must not be touched afterwards then
      bool removed_during_callback = false;
      cb->removed_during_callback_ = &removed_during_callback;
      cb->execute();
      if (!removed_during_callback) {
        cb->removed_during_callback_ = nullptr;
        cb->callback_completed_.store(true, std::memory_order_release);
      }
      lock();
    }
    unlock(stop_requested_flag);
    return true;
  }

private:
  friend detail::inplace_stop_callback_base;
  template<typename>
  friend class inplace_stop_callback;

  static constexpr std::uint8_t stop_requested_flag = 1;
  static constexpr std::uint8_t locked_flag = 2;

  mutable std::atomic<std::uint8_t> state_{0};
  mutable detail::inplace_stop_callback_base* callbacks_ = nullptr;
  std::thread::id notifying_thread_;

  std::uint8_t lock() const noexcept
  {
    auto old = state_.load(std::memory_order_relaxed);
    while (true) {
      while ((old & locked_flag) != 0) {
        std::this_thread::yield();
        old = state_.load(std::memory_order_relaxed);
      }
      if (state_.compare_exchange_weak(old, old | locked_flag, std::memory_order_acquire, std::memory_order_relaxed))
        return old;
    }
  }

  void unlock(std::uint8_t old_state) const noexcept { state_.store(old_state, std::memory_order_release); }

  bool try_lock_unless_stop_requested(bool set_stop_requested) const noexcept
  {
    std::uint8_t old = state_.load(std::memory_order_relaxed);
    do {
      while (true) {
        if ((old & stop_requested_flag) != 0) return false;
        if (old == 0) break;
        std::this_thread::yield();
        old = state_.load(std::memory_order_relaxed);
      }
    } while (!state_.compare_exchange_weak(old, set_stop_requested ? (locked_flag | stop_requested_flag) : locked_flag,
                                           std::memory_order_acq_rel, std::memory_order_relaxed));
    return true;
  }

  // false: a stop was already requested, so the caller runs the callback itself
  bool try_add_callback(detail::inplace_stop_callback_base* cb) const noexcept
  {
    if (!try_lock_unless_stop_requested(false)) return false;
    cb->next_ = callbacks_;
    cb->prev_ptr_ = &callbacks_;
    if (callbacks_ != nullptr) callbacks_->prev_ptr_ = &cb->next_;
    callbacks_ = cb;
    unlock(0);
    return true;
  }

  void remove_callback(detail::inplace_stop_callback_base* cb) const noexcept
  {
    const auto old = lock();
    if (cb->prev_ptr_ != nullptr) {
      // still registered: no stop requested yet, or not reached by `request_stop()`
      *cb->prev_ptr_ = cb->next_;
      if (cb->next_ != nullptr) cb->next_->prev_ptr_ = cb->prev_ptr_;
      unlock(old);
    } else {
      // already taken off the list by `request_stop()`: it is running or has run
      const auto notifying_thread = notifying_thread_;
      unlock(old);
      if (notifying_thread == std::this_thread::get_id()) {
        // destroyed from inside its own callback (or another one on the notifying thread)
        if (cb->removed_during_callback_ != nullptr) *cb->removed_during_callback_ = true;
      } else {
        // the callback runs on another thread: wait until it returns, as [stopcallback.inplace.cons] requires
        while (!cb->callback_completed_.load(std::memory_order_acquire)) std::this_thread::yield();
      }
    }
  }
};

class inplace_stop_token {
public:
  template<typename CallbackFn>
  using callback_type = inplace_stop_callback<CallbackFn>;

  constexpr inplace_stop_token() noexcept = default;

  [[nodiscard]] bool stop_requested() const noexcept { return source_ != nullptr && source_->stop_requested(); }
  [[nodiscard]] constexpr bool stop_possible() const noexcept { return source_ != nullptr; }

  void swap(inplace_stop_token& other) noexcept { std::swap(source_, other.source_); }
  [[nodiscard]] friend constexpr bool operator==(const inplace_stop_token&, const inplace_stop_token&) = default;

private:
  friend inplace_stop_source;
  template<typename>
  friend class inplace_stop_callback;

  const inplace_stop_source* source_ = nullptr;
  explicit constexpr inplace_stop_token(const inplace_stop_source* source) noexcept : source_(source) {}
};

constexpr inplace_stop_token inplace_stop_source::get_token() const noexcept { return inplace_stop_token{this}; }

inline void detail::inplace_stop_callback_base::register_callback() noexcept
{
  if (source_ != nullptr && !source_->try_add_callback(this)) {
    source_ = nullptr;
    execute();  // a stop was already requested: run inline, in the constructor
  }
}

template<typename CallbackFn>
class inplace_stop_callback : private detail::inplace_stop_callback_base {
  static_assert(std::invocable<CallbackFn> && std::destructible<CallbackFn>);
  [[no_unique_address]] CallbackFn fn_;

  static void execute_impl(detail::inplace_stop_callback_base* base) noexcept
  {
    std::move(static_cast<inplace_stop_callback*>(base)->fn_)();
  }

public:
  using callback_type = CallbackFn;

  template<typename Init>
    requires std::constructible_from<CallbackFn, Init>
  explicit inplace_stop_callback(inplace_stop_token token,
                                 Init&& init) noexcept(std::is_nothrow_constructible_v<CallbackFn, Init>) :
      inplace_stop_callback_base(token.source_, &execute_impl), fn_(std::forward<Init>(init))
  {
    register_callback();
  }

  ~inplace_stop_callback()
  {
    if (source_ != nullptr) source_->remove_callback(this);
  }

  inplace_stop_callback(inplace_stop_callback&&) = delete;
};

template<typename CallbackFn>
inplace_stop_callback(inplace_stop_token, CallbackFn) -> inplace_stop_callback<CallbackFn>;

}  // namespace mp_coro

#endif
