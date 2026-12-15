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

// The environment of an awaiting coroutine, as C++26 `std::execution` defines it: an awaiter reads it from the
// promise of the coroutine that awaits it, `get_stop_token(get_env(h.promise()))`, in `await_suspend`. Any awaiter
// written for that protocol gets the stop token of a `mp_coro::task`, and the allocator its frame came from
// (`get_allocator`), and a `mp_coro::task` gets the stop token of any coroutine whose promise provides an environment.
//
// When the standard library provides them (`__cpp_lib_senders`), these names are the standard entities, so that
// `mp_coro::get_stop_token` and `std::get_stop_token` are the same object and using both namespaces is not ambiguous.
// libstdc++ 15 and 16 and libc++ 23 do not provide them yet; then this header implements the subset the library uses.

#include <mp-coro/inplace_stop_token.h>
#include <concepts>
#include <version>

#if defined(__cpp_lib_senders)

#include <execution>
#include <stop_token>

namespace mp_coro {

using std::get_allocator;
using std::get_allocator_t;
using std::get_stop_token;
using std::get_stop_token_t;
using std::never_stop_token;
using std::stop_callback_for_t;
using std::unstoppable_token;
using std::execution::get_env;

}  // namespace mp_coro

#else

#include <stop_token>
#include <type_traits>

#if MP_CORO_STDEXEC_STOP_TOKEN

namespace mp_coro {

// the stop tokens of stdexec (see `mp-coro/inplace_stop_token.h`)
using stdexec::never_stop_token;
using stdexec::stop_callback_for_t;
using stdexec::unstoppable_token;

}  // namespace mp_coro

#else

namespace mp_coro {

/// [stoptoken.never]: a token that can never be stopped.
class never_stop_token {
  struct callback_type_impl {
    explicit callback_type_impl(never_stop_token, auto&&) noexcept {}
  };
public:
  template<typename CallbackFn>
  using callback_type = callback_type_impl;

  static constexpr bool stop_requested() noexcept { return false; }
  static constexpr bool stop_possible() noexcept { return false; }
  [[nodiscard]] friend constexpr bool operator==(const never_stop_token&, const never_stop_token&) = default;
};

namespace detail {

template<typename Token, typename CallbackFn>
struct stop_callback_for {
  using type = typename Token::template callback_type<CallbackFn>;
};
// `std::stop_token` gets `callback_type` only in C++26
template<typename CallbackFn>
struct stop_callback_for<std::stop_token, CallbackFn> {
  using type = std::stop_callback<CallbackFn>;
};

}  // namespace detail

/// [stoptoken.concepts]: the callback type that registers `CallbackFn` with a `Token`.
template<typename Token, typename CallbackFn>
using stop_callback_for_t = typename detail::stop_callback_for<Token, CallbackFn>::type;

/// [stoptoken.concepts]: a token whose `stop_possible()` is a constant expression equal to `false`.
template<typename Token>
concept unstoppable_token =
  requires { typename std::bool_constant<Token::stop_possible()>; } && (!Token::stop_possible());

}  // namespace mp_coro

#endif

namespace mp_coro {

namespace detail {

struct empty_env {};

}  // namespace detail

/// [exec.get.env]: `t.get_env()` if it is valid, an empty environment otherwise.
struct get_env_t {
  template<typename T>
  [[nodiscard]] constexpr decltype(auto) operator()(const T& t) const noexcept
  {
    if constexpr (requires { t.get_env(); })
      return t.get_env();
    else
      return detail::empty_env{};
  }
};
inline constexpr get_env_t get_env{};

/// [exec.get.stop.token]: the stop token of an environment, `never_stop_token` when it has none.
struct get_stop_token_t {
  template<typename Env>
  [[nodiscard]] constexpr auto operator()(const Env& env) const noexcept
  {
    if constexpr (requires { env.query(*this); })
      return env.query(*this);
    else
      return never_stop_token{};
  }
};
inline constexpr get_stop_token_t get_stop_token{};

/// [exec.get.allocator]: the allocator of an environment; ill-formed when it has none.
struct get_allocator_t {
  template<typename Env>
    requires requires(const Env& env, const get_allocator_t& query) { env.query(query); }
  [[nodiscard]] constexpr auto operator()(const Env& env) const noexcept
  {
    return env.query(*this);
  }
};
inline constexpr get_allocator_t get_allocator{};

}  // namespace mp_coro

#endif

namespace mp_coro::detail {

// Another library's query object for the stop token (stdexec's, when the standard library has none) is added by
// specializations in `mp-coro/experimental/stdexec.h`.

/// A query that the environment of the library's promises answers with the stop token.
template<typename Query>
inline constexpr bool is_stop_token_query = std::same_as<Query, get_stop_token_t>;

/// A query that the environment of the library's promises answers with the allocator of the coroutine's frame.
template<typename Query>
inline constexpr bool is_allocator_query = std::same_as<Query, get_allocator_t>;

/// The stop token of an environment, whichever of the known queries it answers.
template<typename Env>
struct env_stop_token {
  [[nodiscard]] static constexpr auto get(const Env& env) noexcept { return get_stop_token(env); }
};

}  // namespace mp_coro::detail
