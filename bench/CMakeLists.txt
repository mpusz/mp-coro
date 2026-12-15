cmake_minimum_required(VERSION 3.10)

find_package(stdexec CONFIG QUIET)

# add_bench(target <dependencies>...)
# With a compiler that implements the language rules, also `<target>_emulated`: the same benchmark with the
# library's emulation forced, so that the cost of the emulation is measured on the same compiler.
function(add_bench target)
    add_executable(${target} ${target}.cpp)
    target_link_libraries(${target} PRIVATE ${ARGN})
    if(${projectPrefix}COROUTINE_LANGUAGE_RULES)
        add_executable(${target}_emulated ${target}.cpp)
        target_link_libraries(${target}_emulated PRIVATE ${ARGN})
        target_compile_definitions(
            ${target}_emulated PRIVATE MP_CORO_LANG_COROUTINE_CONTEXT=0 MP_CORO_LANG_AWAIT_STOPPED=0
        )
    endif()
endfunction()

add_bench(context_bench mp-coro::mp-coro)

add_executable(halo_check halo_check.cpp)
target_link_libraries(halo_check PRIVATE mp-coro::mp-coro)

# cancellation against today's mechanisms; with stdexec also against `std::execution::task`
if(TARGET STDEXEC::stdexec)
    add_bench(cancel_bench mp-coro::mp-coro STDEXEC::stdexec)
else()
    add_bench(cancel_bench mp-coro::mp-coro)
endif()

# the library's `when_all` and `when_any` against std::execution's, natively and through `as_sender`
if(TARGET STDEXEC::stdexec)
    add_bench(group_bench mp-coro::mp-coro STDEXEC::stdexec)
    add_bench(interface_bench mp-coro::mp-coro STDEXEC::stdexec)
    # the same logic as coroutines and as senders: the cost of a frame allocation, and how it is managed
    add_bench(logic_bench mp-coro::mp-coro STDEXEC::stdexec)
endif()
