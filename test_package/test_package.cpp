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


#include <mp-coro/frame_context.h>
#include <mp-coro/sync_await.h>
#include <mp-coro/task.h>
#ifdef MP_CORO_TEST_STDEXEC
#include <mp-coro/experimental/stdexec.h>
#endif
#include <iostream>
#include <memory_resource>

mp_coro::task<int> answer() { co_return 42; }

// the caller context passed explicitly: compiles with or without the language rules
mp_coro::task<int> answer_from(mp_coro::frame_context) { co_return 42; }

int main()
{
  const int a = mp_coro::sync_await(answer()).value();
  const int b = mp_coro::sync_await(answer_from(mp_coro::frame_context{std::pmr::new_delete_resource()})).value();
  int c = 42;
#ifdef MP_CORO_TEST_STDEXEC
  c = std::get<0>(stdexec::sync_wait(mp_coro::experimental::as_sender(answer())).value());
#endif
  std::cout << "mp-coro: " << a << ' ' << b << ' ' << c << '\n';
  return a == 42 && b == 42 && c == 42 ? 0 : 1;
}
