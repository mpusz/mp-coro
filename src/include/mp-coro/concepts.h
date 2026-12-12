// The MIT License (MIT)
//
// Copyright (c) 2021 Mateusz Pusz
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

#include <mp-coro/bits/get_awaiter.h>
#include <mp-coro/bits/type_traits.h>
#include <concepts>
#include <coroutine>
#include <type_traits>

namespace mp_coro {

namespace detail {

template<typename Ret, typename Handle>
Handle func_arg(Ret (*)(Handle));

template<typename Ret, typename T, typename Handle>
Handle func_arg(Ret (T::*)(Handle));

template<typename Ret, typename T, typename Handle>
Handle func_arg(Ret (T::*)(Handle) &);

template<typename Ret, typename T, typename Handle>
Handle func_arg(Ret (T::*)(Handle) &&);

template<typename Ret, typename T, typename Handle>
Handle func_arg(Ret (T::*)(Handle) const);

template<typename Ret, typename T, typename Handle>
Handle func_arg(Ret (T::*)(Handle) const&);

template<typename Ret, typename T, typename Handle>
Handle func_arg(Ret (T::*)(Handle) const&&);

template<typename T>
concept suspend_return_type =
  std::is_void_v<T> || std::is_same_v<T, bool> || specialization_of<T, std::coroutine_handle>;

// `await_suspend` that takes one handle type
template<typename T>
concept suspends_with_declared_handle =
  requires(T&& t, decltype(func_arg(&std::remove_reference_t<T>::await_suspend)) suspend_arg) {
    {
      suspend_arg
    } -> std::convertible_to<std::coroutine_handle<>>;  // TODO Why gcc does not inherit from `std::coroutine_handle<>`?
    { std::forward<T>(t).await_suspend(suspend_arg) } -> suspend_return_type;
  };

// A promise type no awaiter knows: an `await_suspend` that is a template over the awaiting promise accepts it unless
// it requires something of the promise.
struct any_promise {};

// `await_suspend` that is a template over the awaiting promise (it reads the promise's environment, for example)
template<typename T>
concept suspends_with_any_handle = requires(T&& t, std::coroutine_handle<any_promise> h) {
  { std::forward<T>(t).await_suspend(h) } -> suspend_return_type;
};

}  // namespace detail

template<typename T>
concept awaiter = requires(T&& t) {
  { std::forward<T>(t).await_ready() } -> std::convertible_to<bool>;
  std::forward<T>(t).await_resume();
} && (detail::suspends_with_declared_handle<T> || detail::suspends_with_any_handle<T>);

template<typename T, typename Value>
concept awaiter_of = awaiter<T> && requires(T&& t) {
  { std::forward<T>(t).await_resume() } -> std::same_as<Value>;
};

template<typename T>
concept awaitable = requires(T&& t) {
  { detail::get_awaiter(std::forward<T>(t)) } -> awaiter;
};

template<typename T, typename Value>
concept awaitable_of = awaitable<T> && requires(T&& t) {
  { detail::get_awaiter(std::forward<T>(t)) } -> awaiter_of<Value>;
};

}  // namespace mp_coro
