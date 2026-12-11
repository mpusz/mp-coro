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

#include <mp-coro/bits/synchronized_task.h>
#include <mp-coro/concepts.h>
#include <mp-coro/stop.h>
#include <mp-coro/trace.h>
#include <mp-coro/type_traits.h>
#include <atomic>
#include <coroutine>
#include <cstdint>
#include <functional>
#include <optional>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <vector>

namespace mp_coro {

namespace detail {

class when_all_sync : noncopyable {
  std::atomic<std::size_t> counter_;
  std::coroutine_handle<> continuation_;
  inplace_stop_source* stop_source_ = nullptr;
public:
  explicit constexpr when_all_sync(std::size_t count) noexcept : counter_(count + 1)  // +1 for attaching a continuation
  {
  }
  when_all_sync(when_all_sync&& other) noexcept : counter_(other.counter_.load()), continuation_(other.continuation_) {}

  void set_stop_source(inplace_stop_source& source) noexcept { stop_source_ = &source; }

  // One of the operations stopped or failed: the others are asked to stop. The caller has not arrived yet, so
  // the continuation is not resumed from inside `request_stop()`.
  void request_stop() noexcept { stop_source_->request_stop(); }

  // A stop requested by the awaiting coroutine. A stop callback may complete an operation on this thread, inside
  // `request_stop()`; the last one would then resume the continuation, which destroys the stop source while
  // `request_stop()` still runs. Forwarding counts as one more pending completion, so whoever arrives last resumes
  // the continuation, after `request_stop()` returned. Nothing is forwarded once all operations are done.
  void forward_stop() noexcept
  {
    std::size_t count = counter_.load(std::memory_order_relaxed);
    do {
      if (count == 0) return;
    } while (!counter_.compare_exchange_weak(count, count + 1, std::memory_order_acq_rel, std::memory_order_relaxed));
    stop_source_->request_stop();
    notify_awaitable_completed();
  }

  // Returns false when a continuation is being attached when all work is already done
  // and the current coroutine should be resumed right away via Symmetric Control Transfer.
  [[nodiscard]] bool set_continuation(std::coroutine_handle<> cont)
  {
    continuation_ = cont;
    return counter_.fetch_sub(1, std::memory_order_acq_rel) > 1;
  }

  // On completion of each task a counter is being decremented and if the continuation is already
  // attached (a counter was decremented by `set_continuation()`) it is being resumed.
  void notify_awaitable_completed()
  {
    if (counter_.fetch_sub(1, std::memory_order_acq_rel) == 1) continuation_.resume();
  }

  // True if the continuation is already assigned which means that someone already awaited for
  // the awaitable completion.
  [[nodiscard]] bool is_ready() const { return static_cast<bool>(continuation_); }
};

template<typename T>
constexpr std::size_t tasks_size(const T& container)
{
  if constexpr (std::ranges::range<T>)
    return size(container);
  else
    return std::tuple_size_v<T>;
}

template<typename T>
decltype(auto) start_all_tasks(T& container, when_all_sync& sync, inplace_stop_token token)
{
  if constexpr (std::ranges::range<T>)
    for (auto& t : container) t.start(sync, token);
  else
    std::apply([&](auto&... tasks) { (..., tasks.start(sync, token)); }, container);
}

template<typename T, typename Pred>
bool any_task(T& container, Pred pred)
{
  if constexpr (std::ranges::range<T>) {
    for (auto& t : container)
      if (pred(t)) return true;
    return false;
  } else
    return std::apply([&](auto&... tasks) { return (... || pred(tasks)); }, container);
}

// An exception wins over a stop (as in `std::execution::when_all`): the first one is rethrown.
template<typename T>
void rethrow_first_exception(T& container)
{
  any_task(container, [](auto& t) {
    if (t.failed()) (void)t.get();
    return false;
  });
}

template<typename T>
decltype(auto) make_all_results(T&& container)
{
  if constexpr (std::ranges::range<T>) {
    if constexpr (std::is_void_v<typename std::ranges::range_value_t<T>::value_type>) {
      // in case of `void` check for exception and do not return any result
      for (auto& task : container) task.get();
    } else {
      // the awaited results of an lvalue range are references, which a vector stores as `std::reference_wrapper`
      using value_type = typename std::ranges::range_value_t<T>::value_type;
      std::vector<std::conditional_t<std::is_reference_v<value_type>,
                                     std::reference_wrapper<std::remove_reference_t<value_type>>, value_type>>
        result;
      result.reserve(size(container));
      for (auto&& task : std::forward<T>(container)) result.emplace_back(std::forward<decltype(task)>(task).get());
      return result;
    }
  } else {
    return std::apply(
      [&]<typename... Tasks>(Tasks&&... tasks) {
        if constexpr ((... && std::is_void_v<typename std::remove_cvref_t<Tasks>::value_type>)) {
          // in case of all `void` check for exception and do not return any result
          (..., tasks.get());
        } else {
          using ret_type = std::tuple<remove_rvalue_reference_t<decltype(std::forward<Tasks>(tasks).get())>...>;
          return ret_type(std::forward<Tasks>(tasks).get()...);
        }
      },
      std::forward<T>(container));
  }
}

// `MayStop`: one of the operations may complete as stopped, so the group may too.
template<typename T, bool MayStop>
struct when_all_awaitable {
  explicit when_all_awaitable(T&& tasks) : tasks_(std::move(tasks)) {}

  decltype(auto) operator co_await() &
  {
    struct awaiter : signal_base {
      decltype(auto) await_resume()
      {
        TRACE_FUNC();
        this->check_completion();
        return make_all_results(this->awaitable.tasks_);
      }
    };
    return awaiter{{*this}};
  }

  decltype(auto) operator co_await() &&
  {
    struct awaiter : signal_base {
      decltype(auto) await_resume()
      {
        TRACE_FUNC();
        this->check_completion();
        return make_all_results(std::move(this->awaitable.tasks_));
      }
    };
    return awaiter{{*this}};
  }

  /// Await-time context, bound by the awaiting coroutine's promise: a stop requested there stops every operation.
  void set_stop_token(inplace_stop_token token) noexcept { stop_token_ = token; }

private:
  struct awaiter_base {
    struct forward_stop {
      when_all_sync* sync;
      void operator()() const noexcept { sync->forward_stop(); }
    };

    when_all_awaitable& awaitable;
    // in the awaiting frame, for as long as the operations run
    inplace_stop_source stop_source{};
    std::optional<inplace_stop_callback<forward_stop>> on_stop{};

    bool await_ready() const noexcept
    {
      TRACE_FUNC();
      return awaitable.sync_.is_ready();
    }
    bool await_suspend(std::coroutine_handle<> handle)
    {
      TRACE_FUNC();
      awaitable.sync_.set_stop_source(stop_source);
      if (awaitable.stop_token_.stop_possible()) on_stop.emplace(awaitable.stop_token_, forward_stop{&awaitable.sync_});
      start_all_tasks(awaitable.tasks_, awaitable.sync_, stop_source.get_token());
      return awaitable.sync_.set_continuation(handle);
    }

    // One of the operations completed as stopped, and none failed.
    [[nodiscard]] bool group_stopped() const noexcept
    {
      if constexpr (MayStop)
        return any_task(awaitable.tasks_, [](auto& t) { return t.stopped(); }) &&
               !any_task(awaitable.tasks_, [](auto& t) { return t.failed(); });
      else
        return false;
    }

    void check_completion()
    {
      rethrow_first_exception(awaitable.tasks_);
#if !MP_CORO_LANG_AWAIT_STOPPED
      if (group_stopped()) throw operation_stopped{};  // WORKAROUND(no compiler support)
#endif
    }
  };

  // Only a group that may stop declares `await_stopped()`: the awaiting coroutine then completes as stopped.
  struct stopping_awaiter_base : awaiter_base {
    [[nodiscard]] bool await_stopped() const noexcept { return this->group_stopped(); }
  };
  using signal_base = std::conditional_t<MayStop, stopping_awaiter_base, awaiter_base>;

  T tasks_;
  when_all_sync sync_{tasks_size(tasks_)};
  inplace_stop_token stop_token_{};
};

}  // namespace detail

template<awaitable... Awaitables>
awaitable auto when_all(Awaitables&&... awaitables)
{
  TRACE_FUNC();
  auto tasks =
    std::make_tuple(detail::make_synchronized_task<detail::when_all_sync>(std::forward<Awaitables>(awaitables))...);
  return detail::when_all_awaitable<decltype(tasks), (... || may_stop<Awaitables>)>(std::move(tasks));
}

template<std::ranges::range R>
  requires awaitable<std::ranges::range_value_t<R>>
awaitable auto when_all(R&& awaitables)
{
  TRACE_FUNC();
  // the elements of a range passed as an rvalue are moved into the operations, those of an lvalue range are awaited
  // as lvalues
  using element = std::conditional_t<std::is_lvalue_reference_v<R>, std::ranges::range_reference_t<R>,
                                     std::ranges::range_value_t<R>&&>;
  std::vector<decltype(detail::make_synchronized_task<detail::when_all_sync>(std::declval<element>()))> tasks;
  tasks.reserve(size(awaitables));
  for (auto&& awaitable : awaitables)
    tasks.emplace_back(detail::make_synchronized_task<detail::when_all_sync>(static_cast<element>(awaitable)));
  return detail::when_all_awaitable<decltype(tasks), may_stop<std::ranges::range_value_t<R>>>(std::move(tasks));
}

}  // namespace mp_coro
