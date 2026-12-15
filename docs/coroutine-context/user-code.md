# User code first: callbacks, lambdas, virtual interfaces

Part of [Coroutine context and the stopped completion](README.md). A draft for design: it shows the code a user writes
before anything is implemented, so that the examples can be made as simple as possible first and their implementation
checked afterwards.

The scenarios answer [P4506R0] §4.2, which argues that the default argument `std::current_coroutine_context()` breaks
where ordinary C++ composes functions: callbacks and `std::function`, lambdas in `<ranges>` pipelines, and virtual
interfaces. Each scenario shows the same user code three times: in Capy, which passes the frame allocator in a
thread-local slot as [P4506R0] proposes; with `std::execution::task` in C++26, which passes it as an `allocator_arg_t`
parameter; and with this proposal. A section at the end says, for each idea, what the language would add, what a library
adds, and what is still open.

Names from `mp_coro` stand for those of any task type that adopts the proposal. The proposed versions that need no new
rule run as examples on this branch, linked from each scenario; the others are not compiled yet.
For C++26 the task type is assumed to be

```cpp
struct pmr_env { using allocator_type = std::pmr::polymorphic_allocator<>; };
template<class T> using task = std::execution::task<T, pmr_env>;
```

## A router: handlers in `std::function`

A small HTTP framework stores handlers by path and calls the matching one from the coroutine that serves a connection.
This is the example of [P4506R0] §4.2 (`router.get("/items", handle_items)`).

### Capy

```cpp
// framework
using handler = std::function<capy::task<response>(const request&)>;

class router {
  std::map<std::string, handler, std::less<>> routes_;
public:
  void get(std::string path, handler h) { routes_.emplace(std::move(path), std::move(h)); }

  capy::task<response> dispatch(const request& req)
  {
    if (auto it = routes_.find(req.path); it != routes_.end())
      co_return co_await it->second(req);  // the frame of the handler comes from the thread-local slot
    co_return response::not_found();
  }
};

// user
capy::task<response> handle_items(const request& req);

router r;
r.get("/items", handle_items);
r.get("/health", [](const request&) -> capy::task<response> { co_return response::ok(); });
```

The code is short, and the handler's frame comes from whatever the slot holds when `it->second(req)` runs. Inside
`dispatch` that is the right allocator, because Capy sets the slot again whenever a task resumes.

### C++26: `std::execution::task`

```cpp
// framework
using handler = std::function<task<response>(std::allocator_arg_t, std::pmr::polymorphic_allocator<>, const request&)>;

task<response> router::dispatch(const request& req)
{
  auto alloc = co_await std::execution::read_env(std::execution::get_allocator);
  if (auto it = routes_.find(req.path); it != routes_.end())
    co_return co_await it->second(std::allocator_arg, alloc, req);
  co_return response::not_found();
}

// user
task<response> handle_items(std::allocator_arg_t, std::pmr::polymorphic_allocator<>, const request& req);

router r;
r.get("/items", handle_items);
r.get("/health", [](std::allocator_arg_t, std::pmr::polymorphic_allocator<>, const request&) -> task<response> {
  co_return response::ok();
});
```

Every handler and the stored type name the allocator twice. A handler that forgets the two parameters does not fit the
stored type. If the stored type did not name them, every frame would silently come from the default allocator.

### Proposed, with today's rules

```cpp
// framework
using handler = std::function<task<response>(const request&, frame_context)>;

task<response> router::dispatch(const request& req, frame_context = current_coroutine_context())
{
  if (auto it = routes_.find(req.path); it != routes_.end())
    co_return co_await it->second(req, current_coroutine_context());  // in a coroutine body: its own context
  co_return response::not_found();
}

// user
task<response> handle_items(const request& req, frame_context = current_coroutine_context());

router r;
r.get("/items", handle_items);
r.get("/health", [](const request&, frame_context) -> task<response> { co_return response::ok(); });
```

A named handler is declared as any other coroutine of the task type, so the user writes nothing more for the router.
The framework names `frame_context` once, in the stored type, and passes it once, at the call. A lambda handler names
the parameter without a default, because a lambda's call operator is called through `std::function` anyway.
[P4506R0] §4.2 is right that `std::function<task<response>(const request&)>` cannot hold `handle_items`: that line
does not compile.

### Proposed, with a library wrapper

`std::function` loses the default because the default argument belongs to the call, not to the type. A wrapper whose
own call operator declares the default gives it back:

```cpp
// framework
// = with_coroutine_context<std::function<Sig>>: stores a std::function<task<response>(const request&, frame_context)>
using handler = mp_coro::experimental::function<task<response>(const request&)>;

task<response> router::dispatch(const request& req, frame_context = current_coroutine_context())
{
  if (auto it = routes_.find(req.path); it != routes_.end())
    co_return co_await it->second(req);  // operator()(const request&, frame_context = current_coroutine_context())
  co_return response::not_found();
}

// user: unchanged from above
r.get("/items", handle_items);
```

`dispatch` now reads like Capy's, and the context still travels as an argument. A framework that gives each request
an arena of its own passes it at the root, which the thread-local slot does only through a guard:

```cpp
spawn(scope, r.dispatch(req, frame_context{&request_arena}));
```

The wrapper is [`<mp-coro/experimental/with_coroutine_context.h>`](../../src/include/mp-coro/experimental/with_coroutine_context.h):
`with_coroutine_context<W<Sig>>` for any wrapper template of that shape, and the aliases `function`,
`move_only_function`, `copyable_function` and `function_ref`. The context type is what `promise.context()` returns for
the signature's return type, so it is not tied to `frame_context`; for a return type that is not such a coroutine, the
wrapper is `W<Sig>` unchanged. It also takes a callable without the context, such as a lambda that captured one, and
ignores the context for it (not `function_ref`, which would refer to a temporary adaptor). Full example:
[`example/router.cpp`](../../example/router.cpp).

## A lambda in a `<ranges>` pipeline

A coroutine starts one task per id and awaits them together. The lambda that makes the tasks is not a coroutine. This
is the second example of [P4506R0] §4.2.

### Capy

```cpp
capy::task<capy::results<int>> price(int id);  // Capy's range `when_all` needs tasks that yield `results<...>`

capy::task<capy::results<int>> total(std::span<const int> ids)
{
  auto [ec, prices] = co_await capy::when_all(ids | std::views::transform([](int id) { return price(id); })
                                                  | std::ranges::to<std::vector>());
  if (ec)
    co_return {ec, 0};
  co_return {{}, std::ranges::fold_left(prices, 0, std::plus{})};
}
```

`ranges::to` calls the lambda while `total` runs, so each `price` frame comes from the slot that `total` set. (The
`error_code` is Capy's, not part of this scenario; the other versions leave errors to exceptions.)

### C++26: `std::execution::task`

```cpp
task<int> price(std::allocator_arg_t, std::pmr::polymorphic_allocator<>, int id);

task<int> total(std::allocator_arg_t, std::pmr::polymorphic_allocator<> alloc, std::span<const int> ids)
{
  auto prices = co_await when_all(ids | std::views::transform([alloc](int id) { return price(std::allocator_arg, alloc, id); })
                                      | std::ranges::to<std::vector>());
  co_return std::ranges::fold_left(prices, 0, std::plus{});
}
```

(`std::execution::when_all` takes a fixed number of senders, not a range; `when_all` here stands for a group over a
range, such as `mp_coro::when_all`.)

### Proposed, with today's rules

```cpp
task<int> price(int id, frame_context = current_coroutine_context());

task<int> total(std::span<const int> ids, frame_context = current_coroutine_context())
{
  auto prices = co_await when_all(ids | std::views::transform([ctx = current_coroutine_context()](int id) { return price(id, ctx); })
                                      | std::ranges::to<std::vector>());
  co_return std::ranges::fold_left(prices, 0, std::plus{});
}
```

`[](int id) { return price(id); }` is ill-formed: no coroutine encloses the call in the lambda's body. The user has to
capture the context and pass it, which is the cost [P4506R0] §4.2 points out. The error is at least a compile error,
not a frame from the wrong allocator. Where the lambda only calls one function, `std::bind_back(price,
current_coroutine_context())` says the same in fewer tokens. Both: [`example/ranges_transform.cpp`](../../example/ranges_transform.cpp).

### Proposed, with a capture rule

A lambda that has a capture-default and appears in a coroutine could capture that coroutine's context, as a lambda in
a member function captures `this`. The context is an implicit entity of the enclosing function, not a variable the body
names:

```cpp
task<int> price(int id, frame_context = current_coroutine_context());

task<int> total(std::span<const int> ids, frame_context = current_coroutine_context())
{
  auto prices = co_await when_all(ids | std::views::transform([=](int id) { return price(id); })
                                      | std::ranges::to<std::vector>());
  co_return std::ranges::fold_left(prices, 0, std::plus{});
}
```

- With `[=]` or `[&]`, a use of `std::current_coroutine_context()` in the lambda's body, including one in a default
  argument at a call there, captures the enclosing coroutine's context by copy. It is a pointer-sized value, so `[&]`
  copies it too. `[=]` no longer captures `this` implicitly (deprecated in C++20), because users expected `*this` to be
  copied and got a pointer. The context has no such ambiguity: a copy is all there is.
- With `[]` or an explicit capture list that does not name it, the call stays ill-formed, as today. The diagnostic can
  suggest `[=]` or `ctx = std::current_coroutine_context()`.
- Nested lambdas pass it on through each level that has a capture-default, as for any other captured entity.
- A lambda that is itself a coroutine keeps using its own promise.

The rule follows what users already expect from `[&]` and `this`. A lambda that escapes the coroutine keeps a copy of
the context, as an explicit capture would; whatever the context points to must outlive it either way.

## A virtual interface, compiled separately

A storage interface has implementations in other translation units. The caller sees only the base class.

### Capy

```cpp
// storage.h
struct storage {
  virtual ~storage() = default;
  virtual capy::task<std::string> load(std::string_view key) = 0;
};

// file_storage.h
struct file_storage : storage {
  capy::task<std::string> load(std::string_view key) override;
};

// file_storage.cpp
capy::task<std::string> file_storage::load(std::string_view key) { /* ... */ }

// caller
std::string v = co_await s.load("config");
```

### C++26: `std::execution::task`

```cpp
// storage.h
struct storage {
  virtual ~storage() = default;
  virtual task<std::string> load(std::allocator_arg_t, std::pmr::polymorphic_allocator<>, std::string_view key) = 0;
};

// file_storage.h
struct file_storage : storage {
  task<std::string> load(std::allocator_arg_t, std::pmr::polymorphic_allocator<>, std::string_view key) override;
};

// file_storage.cpp
task<std::string> file_storage::load(std::allocator_arg_t, std::pmr::polymorphic_allocator<>, std::string_view key) { /* ... */ }

// caller
auto alloc = co_await std::execution::read_env(std::execution::get_allocator);
std::string v = co_await s.load(std::allocator_arg, alloc, "config");
```

### Proposed

```cpp
// storage.h
struct storage {
  virtual ~storage() = default;
  virtual task<std::string> load(std::string_view key, frame_context = current_coroutine_context()) = 0;
};

// file_storage.h
struct file_storage : storage {
  task<std::string> load(std::string_view key, frame_context = current_coroutine_context()) override;
};

// file_storage.cpp
task<std::string> file_storage::load(std::string_view key, frame_context) { /* ... the coroutine body never names it */ }

// caller
std::string v = co_await s.load("config");
```

The call site is the same as Capy's ([`example/virtual_interface.cpp`](../../example/virtual_interface.cpp)). The
interface and each override name one parameter more. The definition leaves it
unnamed, because the promise finds it among the parameters, as `frame_context_promise` does. A default argument of a
virtual function comes from the static type of the call, so the override repeats it for calls through `file_storage&`.
Every declaration has the same default, so the usual trap of differing defaults cannot arise. A code base that forbids
default arguments on virtual functions (C++ Core Guidelines C.140, clang-tidy `google-default-arguments`) can use the
non-virtual interface idiom instead: a public non-virtual `load` with the default forwards to a protected virtual
`do_load` without it. It works, but it doubles every function of the interface.

[P4506R0] §4.2 also notes that adopting the parameter changes the mangled names of existing coroutines. That is true of
any parameter-list design, `allocator_arg_t` included, and not of the slot. An existing library that adopts the
proposal changes its ABI once; a new library does not.

## What each idea needs

| Idea | Language | Library | Open |
| --- | --- | --- | --- |
| Router with `frame_context` in the stored type | nothing new | nothing new | none: works with the prototype as it is |
| `mp_coro::experimental::function` | nothing new | `with_coroutine_context<W<Sig>>`, which stores `W<Sig'>` with the context type appended to `Sig` and declares `operator()(Args..., C ctx = <the caller's context>)`; `function` and the other wrappers are aliases of it. `W` is a variadic template template parameter, because libstdc++ declares `std::move_only_function` as `template<class...>`; `operator()` is constrained on the wrapper being invocable, so a `&&` signature rejects an lvalue call without a hard error; six partial specializations rewrite `Sig`, since `noexcept` is deduced | whether `std` should have it, or the standard wrappers should do it for a return type whose promise has `context()`. Tested on the prototype (C++23 and C++26, with ASan and UBSan) with `std::function`, `std::move_only_function` (`&&`, `const noexcept`), `std::copyable_function` and `std::function_ref`: the default is evaluated at the call, and a call outside a coroutine is ill-formed, reported once, at the call ([test](../../test/with_coroutine_context_test.cpp)) |
| Capture rule for lambdas with a capture-default | `[=]` and `[&]` capture the enclosing coroutine's context; the prototype synthesizes a capture as for `this` | nothing | nested lambdas; a generic lambda instantiated outside the coroutine; whether EWG accepts a capture that the body does not spell |
| Virtual interface | nothing new | nothing new | the ABI change for libraries that already ship coroutines |

Not taken here: a fallback to the slot of [P4506R0] where no coroutine encloses the call. It would make `std::function`
and the lambda work unchanged, but a call outside a coroutine would again get whatever the slot holds, silently, which
is the problem the proposal removes.

[P4506R0]: https://isocpp.org/files/papers/P4506R0.pdf
