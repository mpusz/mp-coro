cmake_minimum_required(VERSION 3.10)

add_executable(context_bench context_bench.cpp)
target_link_libraries(context_bench PRIVATE mp-coro::mp-coro)

add_executable(halo_check halo_check.cpp)
target_link_libraries(halo_check PRIVATE mp-coro::mp-coro)

# cancellation against today's mechanisms; with stdexec also against `std::execution::task`
find_package(stdexec CONFIG QUIET)
add_executable(cancel_bench cancel_bench.cpp)
target_link_libraries(cancel_bench PRIVATE mp-coro::mp-coro)
if(TARGET STDEXEC::stdexec)
    target_link_libraries(cancel_bench PRIVATE STDEXEC::stdexec)
endif()
