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


// The library's `when_all` and `when_any` against std::execution's (`stdexec::when_all`, `exec::when_any` over
// `as_sender`): the same scenarios, the same outcomes. Then the environment of a pipeline: a task takes its allocator
// and its stop token from the senders around it, and passes them on to the senders it awaits. Needs stdexec.

#if defined(__GNUC__) && !defined(__clang__)
// GCC reports stdexec::task's sized `operator delete` as mismatched with its `operator new`, and an overflow in the
// type-erased scheduler that stdexec::task holds (false positives in stdexec)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif

#include <exec/when_any.hpp>
#include <mp-coro/experimental/stdexec.h>
#include <mp-coro/inplace_stop_token.h>
#include <mp-coro/spawn.h>
#include <mp-coro/stop.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#include <mp-coro/when_all.h>
#include <mp-coro/when_any.h>
#include <stdexec/execution.hpp>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory_resource>
#include <optional>
#include <stdexcept>
#include <thread>
#include <tuple>

using mp_coro::frame_context;
using mp_coro::task;
using mp_coro::experimental::as_sender;

#define CHECK(...)                                                                         \
  do {                                                                                     \
    if (!(__VA_ARGS__)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #__VA_ARGS__); \
      std::abort();                                                                        \
    }                                                                                      \
  } while (false)

// With the language rule the caller context is a default argument; without it the caller passes it explicitly.
#if MP_CORO_LANG_COROUTINE_CONTEXT
#define CALLER_CONTEXT [[maybe_unused]] frame_context ctx = mp_coro::current_coroutine_context()
#define WITH_CONTEXT(...) (__VA_ARGS__)
#else
#define CALLER_CONTEXT [[maybe_unused]] frame_context ctx
#define WITH_CONTEXT(...) (__VA_ARGS__ __VA_OPT__(, ) co_await mp_coro::current_context)
#endif

namespace {

std::atomic<int> unwound{0};

struct counts_unwinding {
  counts_unwinding() = default;
  counts_unwinding(counts_unwinding&&) = delete;
  ~counts_unwinding() { ++unwound; }
};

task<int> value_of(int v, CALLER_CONTEXT) { co_return v; }

task<int> waits_for_stop(CALLER_CONTEXT)
{
  counts_unwinding c;
  co_await mp_coro::until_stopped{};
  co_return -1;  // never reached
}

task<int> fails(CALLER_CONTEXT)
{
  co_await std::suspend_never{};
  throw std::runtime_error("failed");
}

task<int> stops_by_itself(CALLER_CONTEXT)
{
  co_await stdexec::just_stopped();
  co_return -2;  // never reached
}

enum class outcome { value, error, stopped };

// `sync_await` on the native group
template<typename A>
outcome native(A&& group, mp_coro::inplace_stop_token token = {})
{
  try {
    return mp_coro::sync_await(std::forward<A>(group), token) ? outcome::value : outcome::stopped;
  } catch (const std::runtime_error&) {
    return outcome::error;
  }
}

// `sync_wait` on the std::execution group; the stop token reaches it through the environment
template<typename S>
outcome std_execution(S&& group, stdexec::inplace_stop_token token = {})
{
  try {
    return stdexec::sync_wait(stdexec::write_env(std::forward<S>(group), stdexec::prop{stdexec::get_stop_token, token}))
             ? outcome::value
             : outcome::stopped;
  } catch (const std::runtime_error&) {
    return outcome::error;
  }
}

void when_all_values()
{
  const auto r = mp_coro::sync_await(mp_coro::when_all(value_of(1, frame_context{}), value_of(2, frame_context{})));
  const auto s = stdexec::sync_wait(
    stdexec::when_all(as_sender(value_of(1, frame_context{})), as_sender(value_of(2, frame_context{}))));
  CHECK(r && s && *r == *s);
}

void when_all_a_failure_stops_the_siblings()
{
  unwound = 0;
  CHECK(native(mp_coro::when_all(waits_for_stop(frame_context{}), fails(frame_context{}))) == outcome::error);
  CHECK(std_execution(stdexec::when_all(as_sender(waits_for_stop(frame_context{})),
                                        as_sender(fails(frame_context{})))) == outcome::error);
  CHECK(unwound == 2);
}

void when_all_a_stopped_child_stops_the_group()
{
  unwound = 0;
  CHECK(native(mp_coro::when_all(waits_for_stop(frame_context{}), stops_by_itself(frame_context{}))) ==
        outcome::stopped);
  CHECK(std_execution(stdexec::when_all(as_sender(waits_for_stop(frame_context{})),
                                        as_sender(stops_by_itself(frame_context{})))) == outcome::stopped);
  CHECK(unwound == 2);
}

void when_all_a_stop_from_another_thread()
{
  for (int i = 0; i < 50; ++i) {
    {
      mp_coro::inplace_stop_source src;
      std::thread stopper([&] { src.request_stop(); });
      CHECK(native(mp_coro::when_all(waits_for_stop(frame_context{}), waits_for_stop(frame_context{})),
                   src.get_token()) == outcome::stopped);
      stopper.join();
    }
    {
      stdexec::inplace_stop_source src;
      std::thread stopper([&] { src.request_stop(); });
      CHECK(std_execution(
              stdexec::when_all(as_sender(waits_for_stop(frame_context{})), as_sender(waits_for_stop(frame_context{}))),
              src.get_token()) == outcome::stopped);
      stopper.join();
    }
  }
}

void when_any_the_first_value_wins()
{
  unwound = 0;
  const auto r = mp_coro::sync_await(mp_coro::when_any(waits_for_stop(frame_context{}), value_of(7, frame_context{})));
  const auto s = stdexec::sync_wait(
    exec::when_any(as_sender(waits_for_stop(frame_context{})), as_sender(value_of(7, frame_context{}))));
  CHECK(r && s && *r == 7 && std::get<0>(*s) == 7);
  CHECK(unwound == 2);
}

void when_any_the_first_error_wins()
{
  CHECK(native(mp_coro::when_any(waits_for_stop(frame_context{}), fails(frame_context{}))) == outcome::error);
  CHECK(std_execution(exec::when_any(as_sender(waits_for_stop(frame_context{})), as_sender(fails(frame_context{})))) ==
        outcome::error);
}

void when_any_a_stop_that_comes_first_wins()
{
  CHECK(native(mp_coro::when_any(stops_by_itself(frame_context{}), waits_for_stop(frame_context{}))) ==
        outcome::stopped);
  CHECK(std_execution(exec::when_any(as_sender(stops_by_itself(frame_context{})),
                                     as_sender(waits_for_stop(frame_context{})))) == outcome::stopped);
}

void when_any_a_stop_from_another_thread()
{
  for (int i = 0; i < 50; ++i) {
    {
      mp_coro::inplace_stop_source src;
      std::thread stopper([&] { src.request_stop(); });
      CHECK(native(mp_coro::when_any(waits_for_stop(frame_context{}), waits_for_stop(frame_context{})),
                   src.get_token()) == outcome::stopped);
      stopper.join();
    }
    {
      stdexec::inplace_stop_source src;
      std::thread stopper([&] { src.request_stop(); });
      CHECK(std_execution(
              exec::when_any(as_sender(waits_for_stop(frame_context{})), as_sender(waits_for_stop(frame_context{}))),
              src.get_token()) == outcome::stopped);
      stopper.join();
    }
  }
}

// The two worlds mixed: a native group of a task that awaits a std::execution group, and the other way.
task<int> awaits_std_group(CALLER_CONTEXT)
{
  const auto [a, b] =
    co_await stdexec::when_all(as_sender(value_of WITH_CONTEXT(1)), as_sender(value_of WITH_CONTEXT(2)));
  co_return a + b;
}

task<int> awaits_native_group(CALLER_CONTEXT)
{
  const auto [a, b] = co_await mp_coro::when_all(value_of WITH_CONTEXT(4), value_of WITH_CONTEXT(5));
  co_return a + b;
}

void mixed()
{
  const auto r =
    mp_coro::sync_await(mp_coro::when_any(awaits_std_group(frame_context{}), waits_for_stop(frame_context{})));
  CHECK(r && *r == 3);
  const auto s = stdexec::sync_wait(
    exec::when_any(as_sender(awaits_native_group(frame_context{})), as_sender(waits_for_stop(frame_context{}))));
  CHECK(s && std::get<0>(*s) == 9);
}

// In a task, `stdexec::when_all` of tasks is the library's group: the domain of the task's environment transforms it
// ([exec.as.awaitable] p7.2 when it is awaited, [exec.connect] when it is connected inside a pipeline). Anywhere
// else it is std::execution's group of tasks connected as senders.
using awaiting_env = mp_coro::experimental::detail::awaiting_env;
using two_tasks = decltype(stdexec::when_all(std::declval<task<int>>(), std::declval<task<int>>()));
static_assert(std::same_as<decltype(stdexec::transform_sender(std::declval<two_tasks>(), std::declval<awaiting_env>())),
                           mp_coro::experimental::detail::native_when_all<int, int>>);
static_assert(
  std::same_as<std::remove_cvref_t<decltype(stdexec::transform_sender(std::declval<two_tasks>(), stdexec::env<>{}))>,
               two_tasks>);

task<int> std_groups_in_a_task(CALLER_CONTEXT)
{
  const auto [a, b] = co_await stdexec::when_all(value_of WITH_CONTEXT(1), value_of WITH_CONTEXT(2));  // awaited
  const int c = co_await (stdexec::when_all(value_of WITH_CONTEXT(3), value_of WITH_CONTEXT(4)) |
                          stdexec::then([](int x, int y) { return x + y; }));  // connected inside a pipeline
  co_return a + b + c;
}

task<int> std_group_with_a_failure(CALLER_CONTEXT)
{
  const auto [a, b] = co_await stdexec::when_all(waits_for_stop WITH_CONTEXT(), fails WITH_CONTEXT());
  co_return a + b;  // never reached
}

task<int> std_group_with_a_stop(CALLER_CONTEXT)
{
  const auto [a, b] = co_await stdexec::when_all(waits_for_stop WITH_CONTEXT(), stops_by_itself WITH_CONTEXT());
  co_return a + b;  // never reached
}

void std_when_all_in_a_task_is_the_native_group()
{
  CHECK(mp_coro::sync_await(std_groups_in_a_task(frame_context{})) == 10);
  const int before = unwound;
  CHECK(native(std_group_with_a_failure(frame_context{})) == outcome::error);
  CHECK(native(std_group_with_a_stop(frame_context{})) == outcome::stopped);
  CHECK(unwound == before + 2);  // the waiting sibling was stopped and unwound in both
  mp_coro::inplace_stop_source src;
  src.request_stop();
  CHECK(native(std_group_with_a_stop(frame_context{}), src.get_token()) == outcome::stopped);
}

// ---- the environment of a pipeline: what senders give a task, and what a task gives the senders it awaits ----

class counting_resource : public std::pmr::memory_resource {
public:
  std::atomic<int> allocations = 0, live = 0;
private:
  void* do_allocate(std::size_t n, std::size_t a) override
  {
    ++allocations;
    ++live;
    return std::pmr::new_delete_resource()->allocate(n, a);
  }
  void do_deallocate(void* p, std::size_t n, std::size_t a) override
  {
    --live;
    std::pmr::new_delete_resource()->deallocate(p, n, a);
  }
  [[nodiscard]] bool do_is_equal(const memory_resource& o) const noexcept override { return this == &o; }
};

using pmr_allocator = std::pmr::polymorphic_allocator<std::byte>;

// `noinline` keeps every frame on the heap: with inlining Clang elides them (HALO), which is right but leaves
// nothing to count.
[[gnu::noinline]] task<int> reads_its_environment(counting_resource* expected, int v, CALLER_CONTEXT)
{
  // senders awaited in a task read the task's environment
  const pmr_allocator alloc = co_await stdexec::read_env(stdexec::get_allocator);
  CHECK(alloc.resource() == expected);
  const auto token = co_await stdexec::read_env(stdexec::get_stop_token);
  CHECK(token.stop_possible());  // the pipeline's stop token, forwarded by the task's operation
  co_return v;
}

[[gnu::noinline]] task<int> creates_a_child(counting_resource* expected, CALLER_CONTEXT)
{
  co_return co_await reads_its_environment WITH_CONTEXT(expected, 7);  // the context flows to the child
}

void a_task_takes_the_allocator_and_the_stop_token_of_the_pipeline()
{
  counting_resource res;
  stdexec::inplace_stop_source src;
  {
    const auto r = stdexec::sync_wait(
      stdexec::write_env(as_sender([&](frame_context c) { return creates_a_child(&res, c); }),  // created in `connect`
                         stdexec::env{stdexec::prop{stdexec::get_allocator, pmr_allocator(&res)},
                                      stdexec::prop{stdexec::get_stop_token, src.get_token()}}));
    CHECK(r && std::get<0>(*r) == 7);
  }
  CHECK(res.allocations == 2);  // the task and its child, both from the pipeline's resource; the operation needs none
  CHECK(res.live == 0);
}

[[gnu::noinline]] task<int> passes_the_allocator_on(counting_resource* expected, CALLER_CONTEXT)
{
  // a sender created in this task takes the allocator from the task's environment, here to create a task in turn
  co_return co_await as_sender([=](frame_context c) { return reads_its_environment(expected, 5, c); });
}

void a_task_passes_the_allocator_on_to_the_senders_it_awaits()
{
  counting_resource res;
  stdexec::inplace_stop_source src;
  {
    const auto r = stdexec::sync_wait(
      stdexec::write_env(as_sender([&](frame_context c) { return passes_the_allocator_on(&res, c); }),
                         stdexec::env{stdexec::prop{stdexec::get_allocator, pmr_allocator(&res)},
                                      stdexec::prop{stdexec::get_stop_token, src.get_token()}}));
    CHECK(r && std::get<0>(*r) == 5);
  }
  CHECK(res.allocations == 2);  // the task of each of the two operations
  CHECK(res.live == 0);
}

// An allocator that is not polymorphic: the frames allocate through it.
template<typename T>
struct counting_allocator {
  using value_type = T;
  std::atomic<int>* count;
  explicit counting_allocator(std::atomic<int>* c) noexcept : count(c) {}
  template<typename U>
  explicit(false) counting_allocator(const counting_allocator<U>& other) noexcept : count(other.count)
  {
  }
  T* allocate(std::size_t n)
  {
    ++*count;
    return std::allocator<T>{}.allocate(n);
  }
  void deallocate(T* p, std::size_t n) noexcept
  {
    --*count;
    std::allocator<T>{}.deallocate(p, n);
  }
  friend bool operator==(const counting_allocator&, const counting_allocator&) = default;
};

void any_allocator_of_the_pipeline_allocates_the_frames()
{
  std::atomic<int> live = 0;
  int during = 0;
  const auto r =
    stdexec::sync_wait(stdexec::write_env(as_sender([&](frame_context c) -> task<int> {
                                            return [](int* seen, std::atomic<int>* l, frame_context) -> task<int> {
                                              *seen = l->load();  // the adapter and this frame
                                              co_return 3;
                                            }(&during, &live, c);
                                          }),
                                          stdexec::prop{stdexec::get_allocator, counting_allocator<std::byte>(&live)}));
  CHECK(r && std::get<0>(*r) == 3);
  CHECK(during == 2);
  CHECK(live == 0);
}

[[gnu::noinline]] task<int> outlives_its_creator(CALLER_CONTEXT) { co_return 9; }

void a_frame_may_outlive_the_operation_that_allocated_it()
{
  // the task created in `connect` returns a child created with its context: the child outlives the operation, and the
  // adapter of the allocator lives as long as the child's frame
  std::atomic<int> live = 0;
  {
    auto r = stdexec::sync_wait(stdexec::write_env(
      as_sender([](frame_context c) -> task<task<int>> {
        return [](frame_context) -> task<task<int>> { co_return outlives_its_creator WITH_CONTEXT(); }(c);
      }),
      stdexec::prop{stdexec::get_allocator, counting_allocator<std::byte>(&live)}));
    CHECK(r);
    task<int> child = std::move(std::get<0>(*r));
    r.reset();
    CHECK(live == 2);  // the operation is gone: the child's frame and the adapter remain
    const std::optional<int> v = mp_coro::sync_await(std::move(child));
    CHECK(v && *v == 9);
  }
  CHECK(live == 0);
}

// A sender written only against std::execution: it completes with `set_stopped()` once the stop token of its
// receiver's environment is stopped, a stand-in for a pending I/O operation.
struct waits_for_stop_sender {
  using sender_concept = stdexec::sender_t;
  using completion_signatures = stdexec::completion_signatures<stdexec::set_stopped_t()>;

  template<typename Rcvr>
  struct operation {
    struct on_stop {
      operation* self;
      void operator()() const noexcept
      {
        // whoever comes second (this callback or `start`) completes
        if (self->state.exchange(fired, std::memory_order_acq_rel) == started)
          stdexec::set_stopped(std::move(self->rcvr));
      }
    };
    using operation_state_concept = stdexec::operation_state_t;
    using token_type = stdexec::stop_token_of_t<stdexec::env_of_t<Rcvr>>;
    enum : int { initial, started, fired };
    Rcvr rcvr;
    std::atomic<int> state{initial};
    std::optional<stdexec::stop_callback_for_t<token_type, on_stop>> callback;

    explicit operation(Rcvr r) : rcvr(std::move(r)) {}
    operation(operation&&) = delete;
    void start() & noexcept
    {
      callback.emplace(stdexec::get_stop_token(stdexec::get_env(rcvr)), on_stop{this});
      if (state.exchange(started, std::memory_order_acq_rel) == fired) stdexec::set_stopped(std::move(rcvr));
    }
  };

  template<typename Rcvr>
  [[nodiscard]] operation<Rcvr> connect(Rcvr rcvr) &&
  {
    return operation<Rcvr>(std::move(rcvr));
  }
};

task<int> awaits_a_waiting_sender(CALLER_CONTEXT)
{
  counts_unwinding c;
  co_await waits_for_stop_sender{};
  co_return -1;  // never reached
}

void a_stop_of_the_pipeline_reaches_a_sender_awaited_in_a_task()
{
  for (int i = 0; i < 100; ++i) {
    unwound = 0;
    stdexec::inplace_stop_source src;
    std::thread stopper([&] { src.request_stop(); });
    const auto r = stdexec::sync_wait(stdexec::write_env(as_sender(awaits_a_waiting_sender(frame_context{})),
                                                         stdexec::prop{stdexec::get_stop_token, src.get_token()}));
    stopper.join();
    CHECK(!r);  // the sender completed as stopped, the task too, and the pipeline sees stopped
    CHECK(unwound == 1);
  }
}

// ---- the library's tools against the standard counterparts (docs/coroutine-context/measurements.md, "The standard
// adaptors over a task"): the same behavior, or the known difference

task<int> compares_the_stop_tokens(mp_coro::inplace_stop_source* src, CALLER_CONTEXT)
{
  const auto ours = co_await mp_coro::get_stop_token;
  const auto standard = co_await stdexec::read_env(stdexec::get_stop_token);
  CHECK(ours.stop_possible() && standard.stop_possible());
  CHECK(!ours.stop_requested() && !standard.stop_requested());
  src->request_stop();
  CHECK(ours.stop_requested() && standard.stop_requested());  // both see the same request
  co_return 1;
}

void read_env_gives_the_same_stop_token()
{
  mp_coro::inplace_stop_source src;
  const auto r = mp_coro::sync_await(compares_the_stop_tokens(&src, frame_context{}), src.get_token());
  CHECK(r && *r == 1);  // the task never reaches a cancellation point after the request
}

task<int> compares_stopped_as_optional(CALLER_CONTEXT)
{
  const auto ours_value = co_await mp_coro::stopped_as_optional(value_of WITH_CONTEXT(42));
  const auto std_value = co_await stdexec::stopped_as_optional(as_sender(value_of WITH_CONTEXT(42)));
  CHECK(ours_value && std_value && *ours_value == 42 && *std_value == 42);

  const auto ours_stopped = co_await mp_coro::stopped_as_optional(stops_by_itself WITH_CONTEXT());
  const auto std_stopped = co_await stdexec::stopped_as_optional(as_sender(stops_by_itself WITH_CONTEXT()));
  CHECK(!ours_stopped && !std_stopped);

  int errors = 0;
  try {
    (void)co_await mp_coro::stopped_as_optional(fails WITH_CONTEXT());
  } catch (const std::runtime_error&) {
    ++errors;
  }
  try {
    (void)co_await stdexec::stopped_as_optional(as_sender(fails WITH_CONTEXT()));
  } catch (const std::runtime_error&) {
    ++errors;
  }
  CHECK(errors == 2);  // an exception passes through both
  co_return 0;
}

void std_stopped_as_optional_gives_the_same_result()
{
  CHECK(mp_coro::sync_await(compares_stopped_as_optional(frame_context{})) == 0);
}

// The known difference: the standard adaptor needs a value type, `mp_coro`'s takes `void` too. stdexec rejects
// `stdexec::stopped_as_optional(stdexec::just())` with a hard error ("sender must have exactly one value completion
// with at least one argument"), not a constraint, so it cannot be checked here.

task<void> sets(int* out, int v, CALLER_CONTEXT)
{
  *out = v;
  co_return;
}

task<void> stops_without_a_value(int* out, CALLER_CONTEXT)
{
  co_await stdexec::just_stopped();
  *out = -1;  // never reached
}

void sync_wait_gives_the_same_result()
{
  // a value: `mp_coro` gives `optional<int>` (a task may stop), the standard `optional<tuple<int>>`
  const auto ours = mp_coro::sync_await(value_of(42, frame_context{}));
  const auto standard = stdexec::sync_wait(as_sender(value_of(42, frame_context{})));
  CHECK(ours && standard && *ours == 42 && std::get<0>(*standard) == 42);

  // stopped by itself: an empty optional in both
  CHECK(!mp_coro::sync_await(stops_by_itself(frame_context{})));
  CHECK(!stdexec::sync_wait(as_sender(stops_by_itself(frame_context{}))));

  // an exception: rethrown by both
  int errors = 0;
  try {
    (void)mp_coro::sync_await(fails(frame_context{}));
  } catch (const std::runtime_error&) {
    ++errors;
  }
  try {
    (void)stdexec::sync_wait(as_sender(fails(frame_context{})));
  } catch (const std::runtime_error&) {
    ++errors;
  }
  CHECK(errors == 2);

  // a stop requested through the root's token: an empty optional in both
  mp_coro::inplace_stop_source ours_src;
  ours_src.request_stop();
  CHECK(!mp_coro::sync_await(waits_for_stop(frame_context{}), ours_src.get_token()));
  stdexec::inplace_stop_source std_src;
  std_src.request_stop();
  CHECK(!stdexec::sync_wait(stdexec::write_env(as_sender(waits_for_stop(frame_context{})),
                                               stdexec::prop{stdexec::get_stop_token, std_src.get_token()})));
}

void std_spawn_with_a_scope_behaves_the_same()
{
  // `mp_coro::spawn` has no scope and terminates on an exception; the standard `spawn` needs a scope that someone
  // joins and rejects a sender that may fail, so `upon_error` terminates as `mp_coro`'s does.
  const auto terminating = [](std::exception_ptr) noexcept { std::terminate(); };

  int ours = 0;
  mp_coro::spawn(sets(&ours, 1, frame_context{}));
  int standard = 0;
  stdexec::counting_scope scope;
  stdexec::spawn(as_sender(sets(&standard, 1, frame_context{})) | stdexec::upon_error(terminating), scope.get_token());

  // stopped: both just end
  int ours_stopped = 0;
  mp_coro::spawn(stops_without_a_value(&ours_stopped, frame_context{}));
  int std_stopped = 0;
  stdexec::spawn(as_sender(stops_without_a_value(&std_stopped, frame_context{})) | stdexec::upon_error(terminating),
                 scope.get_token());

  stdexec::sync_wait(scope.join());
  CHECK(ours == 1 && standard == 1);
  CHECK(ours_stopped == 0 && std_stopped == 0);
}

void let_value_creates_the_task_from_the_pipeline_allocator()
{
  // `as_sender(factory)` against its composition from standard pieces: the task is created when the pipeline runs,
  // from the pipeline's allocator, in both
  const auto run = [](auto sender, counting_resource& res) {
    stdexec::inplace_stop_source src;
    const auto r = stdexec::sync_wait(
      stdexec::write_env(std::move(sender), stdexec::env{stdexec::prop{stdexec::get_allocator, pmr_allocator(&res)},
                                                         stdexec::prop{stdexec::get_stop_token, src.get_token()}}));
    CHECK(r && std::get<0>(*r) == 7);
  };

  counting_resource ours;
  run(as_sender([&](frame_context c) { return creates_a_child(&ours, c); }), ours);
  counting_resource standard;
  run(stdexec::read_env(stdexec::get_allocator) | stdexec::let_value([&](const pmr_allocator& a) {
        return as_sender(creates_a_child(&standard, frame_context{a.resource()}));
      }),
      standard);

  // the same two frames in both, from the pipeline's resource: the task and its child (a connected task needs no
  // frame of its own)
  CHECK(ours.allocations == 2);
  CHECK(standard.allocations == 2);
  CHECK(ours.live == 0 && standard.live == 0);
}

// The awaiter of a sender reports a stop only if the sender may complete with `set_stopped()`.
static_assert(!mp_coro::may_stop<mp_coro::experimental::sender_awaiter<decltype(stdexec::just(1))>>);
static_assert(mp_coro::may_stop<mp_coro::experimental::sender_awaiter<decltype(stdexec::just_stopped())>>);

// A coroutine type with neither `return_stopped()` nor `unhandled_stopped()` awaits the library's sender awaiter of a
// sender that cannot stop. With the language rule it would be ill-formed if `await_stopped()` were not a
// `static constexpr` `false`.
struct plain {
  struct promise_type {
    int value = 0;
    plain get_return_object() { return {std::coroutine_handle<promise_type>::from_promise(*this)}; }
    static std::suspend_never initial_suspend() noexcept { return {}; }
    static std::suspend_always final_suspend() noexcept { return {}; }
    void return_value(int v) { value = v; }
    [[noreturn]] static void unhandled_exception() { std::terminate(); }
    template<stdexec::sender S>
    auto await_transform(S&& s)
    {
      return mp_coro::experimental::sender_awaiter<S>(std::forward<S>(s), mp_coro::detail::promise_env{});
    }
  };
  std::coroutine_handle<promise_type> h;
};

plain awaits_a_sender_that_cannot_stop() { co_return co_await stdexec::just(41) + 1; }

void a_sender_that_cannot_stop_needs_no_stop_hook()
{
  const plain p = awaits_a_sender_that_cannot_stop();
  CHECK(p.h.done());
  CHECK(p.h.promise().value == 42);
  p.h.destroy();
}

// The cancellation point: an awaitable of the library's task, a sender in a pipeline, and in std::execution's task an
// awaitable again, through its `as_awaitable` member.
task<int> passes_a_cancellation_point(int* reached, CALLER_CONTEXT)
{
  co_await mp_coro::stop_if_requested;
  ++*reached;
  co_return 1;
}

stdexec::task<int> std_passes_a_cancellation_point(int* reached)
{
  co_await mp_coro::stop_if_requested;
  ++*reached;
  co_return 1;
}

static_assert(stdexec::sender<mp_coro::stop_if_requested_t>);
static_assert(mp_coro::may_stop<mp_coro::experimental::sender_awaiter<mp_coro::stop_if_requested_t>>);
// A sender is awaitable only through a promise's `await_transform`: in the library's task it may stop only when it
// may complete with `set_stopped()`. `stdexec::task` reports a stop through `unhandled_stopped()`, as C++26 does, so
// nothing it awaits may stop in the sense of the proposed rule.
using task_promise = task<int>::promise_type;
using std_task_promise = stdexec::task<int>::promise_type;
static_assert(!mp_coro::may_stop<decltype(stdexec::just(1))>);
static_assert(!mp_coro::may_stop<decltype(stdexec::just(1)), task_promise>);
static_assert(mp_coro::may_stop<decltype(stdexec::just_stopped()), task_promise>);
static_assert(mp_coro::may_stop<mp_coro::stop_if_requested_t, task_promise>);
static_assert(!mp_coro::may_stop<decltype(stdexec::just_stopped()), std_task_promise>);
// std::execution's task wraps every awaited sender in `affine`. The cancellation point completes where it starts, so
// `affine` gives it back, and the task awaits it through its `as_awaitable` member: no receiver, no operation state, no
// scheduling operation, and no suspension without a stop.
static_assert(std::same_as<decltype(std::declval<std_task_promise&>().await_transform(mp_coro::stop_if_requested)),
                           mp_coro::detail::stop_if_requested_awaiter<std_task_promise>>);

void a_cancellation_point_stops_only_after_a_request()
{
  using mp_coro::stop_if_requested;
  const auto with_token = [](auto&& sndr, stdexec::inplace_stop_token token) {
    return stdexec::sync_wait(
      stdexec::write_env(std::forward<decltype(sndr)>(sndr), stdexec::prop{stdexec::get_stop_token, token}));
  };
  stdexec::inplace_stop_source src;

  // in a pipeline
  CHECK(with_token(stop_if_requested | stdexec::then([] { return 1; }), src.get_token()));
  int reached = 0;
  CHECK(with_token(as_sender(passes_a_cancellation_point(&reached, frame_context{})), src.get_token()));
  CHECK(with_token(std_passes_a_cancellation_point(&reached), src.get_token()));
  CHECK(reached == 2);

  src.request_stop();
  CHECK(!with_token(stop_if_requested | stdexec::then([] { return 1; }), src.get_token()));
  CHECK(!with_token(as_sender(passes_a_cancellation_point(&reached, frame_context{})), src.get_token()));  // unwinds
  CHECK(!with_token(std_passes_a_cancellation_point(&reached), src.get_token()));  // `unhandled_stopped()`
  CHECK(reached == 2);

  // the library's root passes its own stop token to the awaited sender
  mp_coro::inplace_stop_source ours;
  CHECK(mp_coro::sync_await(passes_a_cancellation_point(&reached, frame_context{}), ours.get_token()) == 1);
  ours.request_stop();
  CHECK(!mp_coro::sync_await(passes_a_cancellation_point(&reached, frame_context{}), ours.get_token()));
  CHECK(reached == 3);
}

}  // namespace

int main()
{
  when_all_values();
  when_all_a_failure_stops_the_siblings();
  when_all_a_stopped_child_stops_the_group();
  when_all_a_stop_from_another_thread();
  when_any_the_first_value_wins();
  when_any_the_first_error_wins();
  when_any_a_stop_that_comes_first_wins();
  when_any_a_stop_from_another_thread();
  mixed();
  std_when_all_in_a_task_is_the_native_group();
  a_task_takes_the_allocator_and_the_stop_token_of_the_pipeline();
  a_task_passes_the_allocator_on_to_the_senders_it_awaits();
  any_allocator_of_the_pipeline_allocates_the_frames();
  a_frame_may_outlive_the_operation_that_allocated_it();
  a_stop_of_the_pipeline_reaches_a_sender_awaited_in_a_task();
  a_sender_that_cannot_stop_needs_no_stop_hook();
  read_env_gives_the_same_stop_token();
  std_stopped_as_optional_gives_the_same_result();
  sync_wait_gives_the_same_result();
  std_spawn_with_a_scope_behaves_the_same();
  let_value_creates_the_task_from_the_pipeline_allocator();
  a_cancellation_point_stops_only_after_a_request();
  std::puts("stdexec_interop_test: all passed");
}
