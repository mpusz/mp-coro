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

// EXPERIMENT: a polymorphic function wrapper that passes the caller's context on.
//
// A default argument is not part of a function type, so `std::function<task<R>(A...)>` cannot hold a coroutine
// declared `task<R> f(A..., frame_context = current_coroutine_context())`. `with_coroutine_context<W<Sig>>` takes any
// wrapper template of that shape (`std::function`, `std::move_only_function`, `std::copyable_function`,
// `std::function_ref`, or one from another library) and
//
//   - stores `W<Sig'>`, where `Sig'` is `Sig` with the context appended as the last parameter, with the same
//     qualifiers and `noexcept`;
//   - declares `operator()(A..., C ctx = <the caller's context>)`, so a call in a coroutine names no context, and a
//     root passes one explicitly;
//   - also accepts a callable that takes no context (a factory, or a lambda that captured one), and ignores the
//     context for it; except for `std::function_ref`, which would refer to a temporary adaptor.
//
// The context type `C` is what `promise.context()` returns for `coroutine_traits<R, A...>`: the hook of the proposal
// decides, not a trait of this library. If `R` is not such a coroutine type, `with_coroutine_context<W<Sig>>` is `W<Sig>`.
//
// Not part of the proposal: a candidate for a small library addition, or a rule for the standard wrappers.
// Needs the language feature `std::current_coroutine_context()`.

#include <mp-coro/bits/language_support.h>

#include <concepts>
#include <coroutine>
#include <functional>
#include <type_traits>
#include <utility>

#if !MP_CORO_LANG_COROUTINE_CONTEXT
#error "<mp-coro/experimental/with_coroutine_context.h> needs a compiler that implements `std::current_coroutine_context()`"
#endif

namespace mp_coro::experimental {

// a coroutine returning `R` with parameters `Args...` gives its callees a context
template<typename R, typename... Args>
concept coroutine_with_context =
  requires(typename std::coroutine_traits<R, Args...>::promise_type& p) { p.context(); };

template<typename R, typename... Args>
  requires coroutine_with_context<R, Args...>
using coroutine_context_t =
  std::remove_cvref_t<decltype(std::declval<typename std::coroutine_traits<R, Args...>::promise_type&>().context())>;

// whether `with_coroutine_context<W<Sig>>` may wrap a callable that takes no context in an adaptor that `W` stores;
// `false` for a wrapper that only refers to its target
template<template<typename...> typename W>
inline constexpr bool adapts_callables_without_context = true;

#if defined(__cpp_lib_function_ref)
template<>
inline constexpr bool adapts_callables_without_context<std::function_ref> = false;
#endif

namespace detail {

template<typename... Ts>
struct type_list {};

template<typename Sig>
struct signature;

#define MP_CORO_DETAIL_SIGNATURE(QUALS)                                \
  template<typename R, typename... A, bool NE>                         \
  struct signature<R(A...) QUALS noexcept(NE)> {                       \
    using result = R;                                                  \
    using args = type_list<A...>;                                      \
    template<typename C>                                               \
    using append = R(A..., C) QUALS noexcept(NE);                      \
  };
MP_CORO_DETAIL_SIGNATURE()
MP_CORO_DETAIL_SIGNATURE(&)
MP_CORO_DETAIL_SIGNATURE(&&)
MP_CORO_DETAIL_SIGNATURE(const)
MP_CORO_DETAIL_SIGNATURE(const&)
MP_CORO_DETAIL_SIGNATURE(const&&)
#undef MP_CORO_DETAIL_SIGNATURE

template<typename R, typename Args>
inline constexpr bool returns_coroutine_with_context = false;

template<typename R, typename... A>
inline constexpr bool returns_coroutine_with_context<R, type_list<A...>> = coroutine_with_context<R, A...>;

template<typename R, typename Args>
struct context_of;

template<typename R, typename... A>
struct context_of<R, type_list<A...>> {
  using type = coroutine_context_t<R, A...>;
};

// `self` as the wrapper, with the cv and value category of `Self`
template<typename Self, typename Base>
using as_base_t = std::conditional_t<std::is_lvalue_reference_v<Self>,
                                     std::conditional_t<std::is_const_v<std::remove_reference_t<Self>>, const Base, Base>&,
                                     std::conditional_t<std::is_const_v<std::remove_reference_t<Self>>, const Base, Base>&&>;

// stored for a callable that takes no context
template<typename F, typename C, typename Args>
struct ignore_context;

template<typename F, typename C, typename... A>
struct ignore_context<F, C, type_list<A...>> {
  F f;

  decltype(auto) operator()(A... args, C) & noexcept(std::is_nothrow_invocable_v<F&, A...>)
    requires std::invocable<F&, A...>
  {
    return std::invoke(f, std::forward<A>(args)...);
  }
  decltype(auto) operator()(A... args, C) const& noexcept(std::is_nothrow_invocable_v<const F&, A...>)
    requires std::invocable<const F&, A...>
  {
    return std::invoke(f, std::forward<A>(args)...);
  }
  decltype(auto) operator()(A... args, C) && noexcept(std::is_nothrow_invocable_v<F, A...>)
    requires std::invocable<F, A...>
  {
    return std::invoke(std::move(f), std::forward<A>(args)...);
  }
};

template<typename Base, typename C, typename Args, bool Adapt>
class context_call;

template<typename Base, typename C, typename... A, bool Adapt>
class context_call<Base, C, type_list<A...>, Adapt> : public Base {
  template<typename F>
  using adaptor = ignore_context<std::decay_t<F>, C, type_list<A...>>;

public:
  using Base::Base;

  // a callable that takes no context
  template<typename F>
    requires Adapt && (!std::same_as<std::remove_cvref_t<F>, context_call>) &&
             (!std::constructible_from<Base, F>) && std::constructible_from<Base, adaptor<F>>
  context_call(F&& f) : Base(adaptor<F>{std::forward<F>(f)})
  {
  }

  template<typename Self>
    requires std::invocable<as_base_t<Self, Base>, A..., C>
  decltype(auto) operator()(this Self&& self, A... args, C ctx = __builtin_current_coroutine_context())
  {
    return static_cast<as_base_t<Self, Base>>(self)(std::forward<A>(args)..., ctx);
  }
};

// `R` is not a coroutine type that gives a context: the wrapper is unchanged
template<template<typename...> typename W, typename Sig,
         bool = returns_coroutine_with_context<typename signature<Sig>::result, typename signature<Sig>::args>>
struct with_context_or_not {
  using type = W<Sig>;
};

template<template<typename...> typename W, typename Sig>
struct with_context_or_not<W, Sig, true> {
  using C = typename context_of<typename signature<Sig>::result, typename signature<Sig>::args>::type;
  using type = context_call<W<typename signature<Sig>::template append<C>>, C, typename signature<Sig>::args,
                                  adapts_callables_without_context<W>>;
};

template<typename Wrapper>
struct with_coroutine_context_impl {
  using type = Wrapper;  // not of the shape `W<Sig>`: unchanged
};

template<template<typename...> typename W, typename Sig>
  requires requires { typename signature<Sig>::result; }
struct with_coroutine_context_impl<W<Sig>> : with_context_or_not<W, Sig> {};

}  // namespace detail

template<typename Wrapper>
using with_coroutine_context = typename detail::with_coroutine_context_impl<Wrapper>::type;

template<typename Sig>
using function = with_coroutine_context<std::function<Sig>>;

#if defined(__cpp_lib_move_only_function)
template<typename Sig>
using move_only_function = with_coroutine_context<std::move_only_function<Sig>>;
#endif

#if defined(__cpp_lib_copyable_function)
template<typename Sig>
using copyable_function = with_coroutine_context<std::copyable_function<Sig>>;
#endif

#if defined(__cpp_lib_function_ref)
template<typename Sig>
using function_ref = with_coroutine_context<std::function_ref<Sig>>;
#endif

}  // namespace mp_coro::experimental
