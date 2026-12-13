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

#include <mp-coro/when_all.h>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <memory>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace mp_coro {

namespace detail {

// The first operation to complete, with a value, an exception or as stopped, decides the result, and the others are
// asked to stop. The group completes when all of them did, as stopped if the awaiting coroutine requested a stop and
// one of the operations may stop. `exec::when_any` (stdexec) differs in one respect: it completes as stopped on any
// stop request from the awaiting side, even when no operation can stop.
class when_any_sync : public when_all_sync {
  std::atomic<const void*> winner_{nullptr};
public:
  using when_all_sync::when_all_sync;
  when_any_sync(when_any_sync&& other) noexcept : when_all_sync(std::move(other)), winner_(other.winner_.load()) {}

  template<typename Promise>
  void on_completion(Promise& p) noexcept
  {
    const void* expected = nullptr;
    if (winner_.compare_exchange_strong(expected, std::addressof(p), std::memory_order_relaxed)) request_stop();
  }

  template<typename T>
  [[nodiscard]] bool group_stopped(T& tasks, inplace_stop_token parent) const
  {
    return parent.stop_requested() || find(tasks, [](auto& t) { return t.stopped(); });
  }

  template<typename T>
  void rethrow(T& tasks) const
  {
    find(tasks, [](auto& t) {
      if (t.failed()) (void)t.get();
      return false;
    });
  }

  template<typename T>
  decltype(auto) results(T&& tasks) const
  {
    using task_type = typename first_task<std::remove_cvref_t<T>>::type;
    if constexpr (std::is_void_v<typename task_type::value_type>) {
      rethrow(tasks);
    } else {
      using result_type = remove_rvalue_reference_t<decltype(std::declval<copy_cvref_t<T&&, task_type>>().get())>;
      stopped_optional<result_type> out;
      find(tasks, [&](auto& t) {
        out.emplace(static_cast<copy_cvref_t<T&&, task_type>>(t).get());
        return true;
      });
      if constexpr (std::is_reference_v<result_type>)
        return static_cast<result_type>(out->get());
      else
        return result_type(std::move(*out));
    }
  }

private:
  // every operation of a `when_any` has the same type
  template<typename T>
  struct first_task : std::type_identity<std::ranges::range_value_t<T>> {};
  template<typename... Ts>
  struct first_task<std::tuple<Ts...>> : std::type_identity<std::tuple_element_t<0, std::tuple<Ts...>>> {};

  template<typename A, typename B>
  using copy_cvref_t = std::conditional_t<std::is_lvalue_reference_v<A>, B&, B&&>;

  // calls `f` with the operation that completed first
  template<typename T, typename F>
  bool find(T& tasks, F f) const
  {
    const void* const winner = winner_.load(std::memory_order_relaxed);
    assert(winner != nullptr && "when_any of no operations");
    return any_task(tasks, [&](auto& t) { return t.id() == winner && f(t); });
  }
};

}  // namespace detail

/// Completes with the result of the first of `awaitables` to complete (all of the same result type), after asking
/// the others to stop and waiting for them (`exec::when_any`).
template<awaitable A, awaitable... As>
  requires(std::same_as<await_result_t<A>, await_result_t<As>> && ...)
awaitable auto when_any(A&& a, As&&... as)
{
  TRACE_FUNC();
  auto tasks = std::make_tuple(detail::make_synchronized_task<detail::when_any_sync>(std::forward<A>(a)),
                               detail::make_synchronized_task<detail::when_any_sync>(std::forward<As>(as))...);
  return detail::group_awaitable<decltype(tasks), (may_stop<A> || ... || may_stop<As>), detail::when_any_sync>(
    std::move(tasks));
}

/// As above, for a non-empty range.
template<std::ranges::range R>
  requires awaitable<std::ranges::range_value_t<R>>
awaitable auto when_any(R&& awaitables)
{
  TRACE_FUNC();
  // the elements of a range passed as an rvalue are moved into the operations
  using element = std::conditional_t<std::is_lvalue_reference_v<R>, std::ranges::range_reference_t<R>,
                                     std::ranges::range_value_t<R>&&>;
  std::vector<decltype(detail::make_synchronized_task<detail::when_any_sync>(std::declval<element>()))> tasks;
  tasks.reserve(size(awaitables));
  for (auto& awaitable : awaitables)
    tasks.emplace_back(detail::make_synchronized_task<detail::when_any_sync>(static_cast<element>(awaitable)));
  assert(!tasks.empty() && "when_any of no operations");
  return detail::group_awaitable<decltype(tasks), may_stop<std::ranges::range_value_t<R>>, detail::when_any_sync>(
    std::move(tasks));
}

}  // namespace mp_coro
