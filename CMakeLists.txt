cmake_minimum_required(VERSION 3.15)

project(coro CXX)

if (MSVC)
    add_compile_options(/Zc:preprocessor)
    add_compile_options(/utf-8)
    add_compile_options(-DNOMINMAX)
else ()
    add_compile_options(-Wall -Wunused-parameter)
endif ()

include(CheckCXXSourceCompiles)
include(CMakePushCheckState)

function(_coro_detect_exception_support result)
    cmake_push_check_state(RESET)
    # Compile only, so embedded toolchains do not need a runnable/linkable probe executable.
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    # Recheck the current flags if the user clears the public option to restore automatic selection.
    unset(CORO_COMPILER_HAS_EXCEPTIONS CACHE)
    check_cxx_source_compiles("#if !defined(__cpp_exceptions) && !defined(_CPPUNWIND)
#error Compiler exceptions are disabled
#endif
int coro_exception_probe() { return 0; }" CORO_COMPILER_HAS_EXCEPTIONS)
    cmake_pop_check_state()
    set(${result} "${CORO_COMPILER_HAS_EXCEPTIONS}" PARENT_SCOPE)
endfunction()

set(CORO_DISABLE_EXCEPTION_DEFAULT OFF)
if (NOT DEFINED CORO_DISABLE_EXCEPTION)
    _coro_detect_exception_support(CORO_COMPILER_EXCEPTIONS_ENABLED)
    if (NOT CORO_COMPILER_EXCEPTIONS_ENABLED)
        set(CORO_DISABLE_EXCEPTION_DEFAULT ON)
    endif ()
    unset(CORO_COMPILER_EXCEPTIONS_ENABLED)
endif ()
option(CORO_DISABLE_EXCEPTION "Disable exception support" ${CORO_DISABLE_EXCEPTION_DEFAULT})
unset(CORO_DISABLE_EXCEPTION_DEFAULT)
option(CORO_SINGLE_THREAD "Confine coroutine-owned state to one executor thread" OFF)
option(CORO_ENABLE_LOCAL_STORAGE "Enable coroutine local storage" OFF)
option(CORO_ENABLE_FRAME_CACHE "Cache small coroutine frames per thread" OFF)
set(CORO_FRAME_CACHE_SLOTS 2 CACHE STRING "Maximum cached coroutine frames per thread")
set(CORO_FRAME_CACHE_MAX_BYTES 512 CACHE STRING "Maximum cacheable coroutine frame size")
option(CORO_DEBUG_ASYNC_STACK "Enable asynchronous debugger metadata" OFF)

add_library(${PROJECT_NAME} INTERFACE)
target_include_directories(${PROJECT_NAME} INTERFACE include)
target_compile_features(${PROJECT_NAME} INTERFACE cxx_std_20)
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # Symmetric coroutine transfers otherwise accumulate native stack in GCC Debug builds.
    target_compile_options(${PROJECT_NAME} INTERFACE "$<$<COMPILE_LANGUAGE:CXX>:-foptimize-sibling-calls>")
    if (CMAKE_CXX_COMPILER_VERSION VERSION_LESS 11)
        # GCC 10 does not enable coroutines with -std=c++20 alone.
        target_compile_options(${PROJECT_NAME} INTERFACE "$<$<COMPILE_LANGUAGE:CXX>:-fcoroutines>")
    endif ()
endif ()

# Native executors and multithreaded primitives need the platform's thread link flags.
# A threadless standard library can still consume the explicit _st component headers.
cmake_push_check_state(RESET)
check_cxx_source_compiles("#include <mutex>
int main() { return sizeof(std::mutex) == 0; }" CORO_HAS_STD_MUTEX)
if (CORO_HAS_STD_MUTEX)
    # Compile-only cross-toolchain probes cannot prove that a thread library is linkable.
    if (NOT TARGET Threads::Threads AND NOT CMAKE_TRY_COMPILE_TARGET_TYPE STREQUAL "STATIC_LIBRARY")
        set(THREADS_PREFER_PTHREAD_FLAG TRUE)
        find_package(Threads QUIET)
    endif ()
    if (TARGET Threads::Threads)
        target_link_libraries(${PROJECT_NAME} INTERFACE Threads::Threads)
    endif ()
endif ()
cmake_pop_check_state()

if (CORO_DEBUG_ASYNC_STACK)
    target_compile_definitions(${PROJECT_NAME} INTERFACE CORO_DEBUG_ASYNC_STACK)
endif ()

if (CORO_DISABLE_EXCEPTION)
    target_compile_definitions(${PROJECT_NAME} INTERFACE CORO_DISABLE_EXCEPTION)
endif ()
if (CORO_SINGLE_THREAD)
    target_compile_definitions(${PROJECT_NAME} INTERFACE CORO_SINGLE_THREAD)
endif ()
if (CORO_ENABLE_FRAME_CACHE)
    target_compile_definitions(${PROJECT_NAME} INTERFACE CORO_ENABLE_FRAME_CACHE
        CORO_FRAME_CACHE_SLOTS=${CORO_FRAME_CACHE_SLOTS}
        CORO_FRAME_CACHE_MAX_BYTES=${CORO_FRAME_CACHE_MAX_BYTES})
endif ()
if (CORO_ENABLE_LOCAL_STORAGE)
    target_compile_definitions(${PROJECT_NAME} INTERFACE CORO_ENABLE_LOCAL_STORAGE)
endif ()

# Test
set(CORO_BUILD_TEST_DEFAULT OFF)
if (CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(CORO_BUILD_TEST_DEFAULT ON)
endif ()
option(CORO_BUILD_TEST "Build tests" ${CORO_BUILD_TEST_DEFAULT})
unset(CORO_BUILD_TEST_DEFAULT)

# Examples
set(CORO_BUILD_EXAMPLES_DEFAULT OFF)
if (CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(CORO_BUILD_EXAMPLES_DEFAULT ON)
endif ()
option(CORO_BUILD_EXAMPLES "Build standalone usage examples" ${CORO_BUILD_EXAMPLES_DEFAULT})
unset(CORO_BUILD_EXAMPLES_DEFAULT)

if (CORO_BUILD_TEST OR CORO_BUILD_EXAMPLES)
    option(CORO_WARNINGS_AS_ERRORS "Treat project build warnings as errors" ON)
    if (CORO_WARNINGS_AS_ERRORS)
        if (MSVC)
            add_compile_options(/WX)
        else ()
            add_compile_options(-Werror)
        endif ()
    endif ()
    option(CORO_ENABLE_SANITIZE_ADDRESS "Enable AddressSanitizer for tests and examples" OFF)
    option(CORO_ENABLE_SANITIZE_THREAD "Enable ThreadSanitizer for tests and examples" OFF)

    if (CORO_ENABLE_SANITIZE_ADDRESS)
        add_compile_options(-fsanitize=address)
        add_link_options(-fsanitize=address)
    endif ()
    if (CORO_ENABLE_SANITIZE_THREAD)
        add_compile_options(-fsanitize=thread)
        add_link_options(-fsanitize=thread)
    endif ()

    if (CORO_DISABLE_EXCEPTION)
        if (MSVC)
            # MSVC: Remove default exception handling flags and add disable flags
            string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
            string(REPLACE "/EHs" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
            string(REPLACE "/EHc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
            add_compile_options(/EHs-c-)
            add_compile_definitions(_HAS_EXCEPTIONS=0)
        else ()
            # GCC/Clang
            add_compile_options(-fno-exceptions)
        endif ()
    endif ()
endif ()

if (CORO_BUILD_TEST AND NOT CORO_SINGLE_THREAD)
    enable_testing()

    function(_coro_add_unit_test target)
        add_executable(${target} ${ARGN})
        target_link_libraries(${target} PRIVATE ${PROJECT_NAME})
        target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/test/detail")
        add_test(NAME ${target} COMMAND ${target})
        set_tests_properties(${target} PROPERTIES TIMEOUT 60 LABELS unit)
    endfunction()

    # test task
    set(TARGET_NAME ${PROJECT_NAME}_task)
    _coro_add_unit_test(${TARGET_NAME} test/coro_task.cpp)
    if (NOT CORO_DISABLE_EXCEPTION)
        foreach (mode post timer)
            add_test(NAME ${TARGET_NAME}_throwing_notify_${mode} COMMAND ${TARGET_NAME} --throwing-notify-${mode})
            set_tests_properties(${TARGET_NAME}_throwing_notify_${mode} PROPERTIES TIMEOUT 10 LABELS unit)
        endforeach ()
    endif ()

    # test task verbose
    set(TARGET_NAME ${PROJECT_NAME}_task_verbose)
    _coro_add_unit_test(${TARGET_NAME} test/coro_task_verbose.cpp)
    target_compile_definitions(${TARGET_NAME} PRIVATE CORO_DEBUG_LEAK_LOG=LOG CORO_DEBUG_LIFECYCLE=LOG)

    # test core lifetime
    set(TARGET_NAME ${PROJECT_NAME}_core_lifetime)
    _coro_add_unit_test(${TARGET_NAME} test/coro_core_lifetime_static.cpp test/coro_core_lifetime.cpp)
    if (NOT CORO_DISABLE_EXCEPTION)
        foreach (kind mt st)
            foreach (op event group semaphore notify_all notify_one close_send close_recv send recv buffered_recv broadcast)
                add_test(NAME coro_reject_${kind}_${op} COMMAND ${TARGET_NAME} ${kind} ${op})
                set_tests_properties(coro_reject_${kind}_${op} PROPERTIES TIMEOUT 10 LABELS unit)
            endforeach ()
        endforeach ()
        foreach (op mutex callback all any all_vector any_vector)
            add_test(NAME coro_reject_${op} COMMAND ${TARGET_NAME} resume ${op})
            set_tests_properties(coro_reject_${op} PROPERTIES TIMEOUT 10 LABELS unit)
        endforeach ()
    endif ()
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-fcoro-aligned-allocation" CORO_TEST_HAS_ALIGNED_COROUTINE_ALLOCATION)
    if (CORO_TEST_HAS_ALIGNED_COROUTINE_ALLOCATION)
        target_compile_options(${TARGET_NAME} PRIVATE -fcoro-aligned-allocation)
        target_compile_definitions(${TARGET_NAME} PRIVATE CORO_TEST_ALIGNED_COROUTINE_ALLOCATION)
    endif ()

    # test asynchronous debugger metadata
    set(TARGET_NAME ${PROJECT_NAME}_debug)
    _coro_add_unit_test(${TARGET_NAME} test/coro_debug_static.cpp test/coro_debug.cpp)
    target_compile_definitions(${TARGET_NAME} PRIVATE CORO_DEBUG_ASYNC_STACK)

    # test core callback
    set(TARGET_NAME ${PROJECT_NAME}_core_callback)
    _coro_add_unit_test(${TARGET_NAME} test/coro_core_callback.cpp)
    # Strict mode exposes differences in extended integer traits on some standard libraries.
    set_target_properties(${TARGET_NAME} PROPERTIES CXX_EXTENSIONS OFF)

    # test core move-only result
    set(TARGET_NAME ${PROJECT_NAME}_core_move_only)
    _coro_add_unit_test(${TARGET_NAME} test/coro_core_move_only.cpp)

    # test mutex
    set(TARGET_NAME ${PROJECT_NAME}_mutex)
    _coro_add_unit_test(${TARGET_NAME} test/coro_mutex.cpp)

    # test condition_variable
    set(TARGET_NAME ${PROJECT_NAME}_condition_variable)
    _coro_add_unit_test(${TARGET_NAME} test/coro_condition_variable.cpp)

    # test condition_variable multi-threaded
    set(TARGET_NAME ${PROJECT_NAME}_condition_variable_mt)
    _coro_add_unit_test(${TARGET_NAME} test/coro_condition_variable_mt.cpp)

    # test channel
    set(TARGET_NAME ${PROJECT_NAME}_channel)
    _coro_add_unit_test(${TARGET_NAME} test/coro_channel.cpp)

    # test broadcast
    set(TARGET_NAME ${PROJECT_NAME}_broadcast)
    _coro_add_unit_test(${TARGET_NAME} test/coro_broadcast.cpp)

    # test when
    set(TARGET_NAME ${PROJECT_NAME}_when)
    _coro_add_unit_test(${TARGET_NAME} test/coro_when.cpp)

    # test wait_group
    set(TARGET_NAME ${PROJECT_NAME}_wait_group)
    _coro_add_unit_test(${TARGET_NAME} test/coro_wait_group.cpp)

    # test wait_group multi-threaded
    set(TARGET_NAME ${PROJECT_NAME}_wait_group_mt)
    _coro_add_unit_test(${TARGET_NAME} test/coro_wait_group_mt.cpp)

    # test async_scope
    set(TARGET_NAME ${PROJECT_NAME}_async_scope)
    _coro_add_unit_test(${TARGET_NAME} test/coro_async_scope.cpp)

    # test latch
    set(TARGET_NAME ${PROJECT_NAME}_latch)
    _coro_add_unit_test(${TARGET_NAME} test/coro_latch.cpp)

    # test event
    set(TARGET_NAME ${PROJECT_NAME}_event)
    _coro_add_unit_test(${TARGET_NAME} test/coro_event.cpp)

    # test semaphore
    set(TARGET_NAME ${PROJECT_NAME}_semaphore)
    _coro_add_unit_test(${TARGET_NAME} test/coro_semaphore.cpp)

    # test semaphore multi-threaded
    set(TARGET_NAME ${PROJECT_NAME}_semaphore_mt)
    _coro_add_unit_test(${TARGET_NAME} test/coro_semaphore_mt.cpp)

    # test multi thread
    set(TARGET_NAME ${PROJECT_NAME}_multi_thread)
    _coro_add_unit_test(${TARGET_NAME} test/coro_multi_thread.cpp)

    # test coro_local (requires CORO_ENABLE_LOCAL_STORAGE)
    set(TARGET_NAME ${PROJECT_NAME}_coro_local)
    _coro_add_unit_test(${TARGET_NAME} test/coro_local.cpp)
    target_compile_definitions(${TARGET_NAME} PRIVATE CORO_ENABLE_LOCAL_STORAGE)

    # Reconfiguration can run without the environment used during the initial configure.
    if (DEFINED ENV{ASIO_PATH})
        set(CORO_TEST_ASIO_PATH "$ENV{ASIO_PATH}" CACHE INTERNAL "ASIO include directory for tests" FORCE)
    endif ()
    message(STATUS "ASIO_PATH: ${CORO_TEST_ASIO_PATH}")
    # test asio adaptor (optional, requires asio and exceptions enabled)
    set(TARGET_NAME ${PROJECT_NAME}_asio_adaptor)
    if (NOT "${CORO_TEST_ASIO_PATH}" STREQUAL "" AND NOT CORO_DISABLE_EXCEPTION)
        _coro_add_unit_test(${TARGET_NAME} test/coro_asio_adaptor.cpp)
        target_include_directories(${TARGET_NAME} SYSTEM PRIVATE "${CORO_TEST_ASIO_PATH}")
        target_compile_definitions(${TARGET_NAME} PRIVATE ASIO_NO_DEPRECATED)
        if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15 AND
                CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16 AND (MINGW OR CORO_ENABLE_SANITIZE_THREAD))
            # GCC 15 misdiagnoses ASIO's inlined coroutine-frame cleanup on MinGW and with TSan.
            # Keep the diagnostics enabled and limit the inlining workaround to this test target.
            target_compile_options(${TARGET_NAME} PRIVATE -fno-inline)
        endif ()
        if (CORO_ENABLE_SANITIZE_THREAD AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            # GCC TSan cannot instrument ASIO's atomic_thread_fence calls. Keep the fences
            # and sanitizer coverage; only this third-party limitation is silenced for its test.
            target_compile_options(${TARGET_NAME} PRIVATE -Wno-tsan)
        endif ()
        if (MINGW)
            target_compile_definitions(${TARGET_NAME} PRIVATE _WIN32_WINNT=0x0601)
            target_link_libraries(${TARGET_NAME} PRIVATE ws2_32 wsock32)
        endif ()
    else ()
        _coro_add_unit_test(${TARGET_NAME} test/coro_empty.cpp)
    endif ()

    set_tests_properties(${PROJECT_NAME}_asio_adaptor PROPERTIES TIMEOUT 120)

    find_package(Python3 QUIET COMPONENTS Interpreter)
    if (Python3_Interpreter_FOUND)
        add_test(NAME ${PROJECT_NAME}_debugger_script
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test/debugger_test.py")
        set_tests_properties(${PROJECT_NAME}_debugger_script PROPERTIES TIMEOUT 30 LABELS unit)
    endif ()
endif ()

if (CORO_BUILD_TEST)
    enable_testing()
    add_executable(coro_single_thread test/coro_single_thread.cpp)
    add_executable(coro_when_single_thread test/coro_when.cpp)
    add_executable(coro_local_single_thread test/coro_local.cpp)
    foreach (target coro_single_thread coro_when_single_thread coro_local_single_thread)
        target_link_libraries(${target} PRIVATE coro)
        target_include_directories(${target} PRIVATE test/detail)
        target_compile_definitions(${target} PRIVATE CORO_SINGLE_THREAD)
        add_test(NAME ${target} COMMAND ${target})
        set_tests_properties(${target} PROPERTIES TIMEOUT 60 LABELS single_thread)
    endforeach ()
    target_compile_definitions(coro_single_thread PRIVATE CORO_ENABLE_LOCAL_STORAGE)
    target_compile_definitions(coro_local_single_thread PRIVATE CORO_ENABLE_LOCAL_STORAGE)
endif ()

if (CORO_BUILD_EXAMPLES)
    enable_testing()
    foreach (example task mutex channel broadcast semaphore condition_variable wait_group latch event when timer callback coro_local)
        set(TARGET_NAME ${PROJECT_NAME}_example_${example})
        add_executable(${TARGET_NAME} examples/${example}.cpp)
        target_link_libraries(${TARGET_NAME} PRIVATE ${PROJECT_NAME})
        add_test(NAME ${TARGET_NAME} COMMAND ${TARGET_NAME})
        set_tests_properties(${TARGET_NAME} PROPERTIES TIMEOUT 15 LABELS examples)
    endforeach ()
endif ()

# Zero-dependency local microbenchmarks (no external network fetch required).
option(CORO_BUILD_MICROBENCH "Build standalone zero-dependency microbenchmarks" OFF)
if (CORO_BUILD_MICROBENCH)
    add_executable(coro_microbench benchmark/microbench.cpp)
    target_link_libraries(coro_microbench PRIVATE ${PROJECT_NAME})

    add_executable(coro_microbench_frame_cache benchmark/microbench.cpp)
    target_link_libraries(coro_microbench_frame_cache PRIVATE ${PROJECT_NAME})
    target_compile_definitions(coro_microbench_frame_cache PRIVATE CORO_ENABLE_FRAME_CACHE)
endif ()

# Optional comparisons; dependencies are fetched only when explicitly enabled.
option(CORO_BUILD_BENCHMARKS "Build comparisons with async_simple and standalone Asio" OFF)
if (CORO_BUILD_BENCHMARKS)
    enable_testing()
    add_subdirectory(benchmark)
endif ()

# Independent from third-party comparisons; the core library has no Valgrind dependency.
option(CORO_BUILD_INSTRUCTION_BENCHMARKS "Record scoped ARM64 Linux Cachegrind and allocation counters" OFF)
if (CORO_BUILD_INSTRUCTION_BENCHMARKS)
    if (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        message(FATAL_ERROR "Instruction recording requires ARM64 Linux")
    endif ()
    if (NOT CMAKE_BUILD_TYPE STREQUAL "Release" OR CORO_DISABLE_EXCEPTION OR CORO_SINGLE_THREAD OR
        CORO_ENABLE_FRAME_CACHE OR CORO_ENABLE_LOCAL_STORAGE OR CORO_DEBUG_ASYNC_STACK OR
        CORO_ENABLE_SANITIZE_ADDRESS OR CORO_ENABLE_SANITIZE_THREAD)
        message(FATAL_ERROR "Instruction recording requires Release with default coro options and no sanitizers")
    endif ()
    find_path(CORO_VALGRIND_INCLUDE_DIR valgrind/cachegrind.h)
    if (NOT CORO_VALGRIND_INCLUDE_DIR)
        message(FATAL_ERROR "Install Valgrind 3.22+ headers for scoped instruction recording")
    endif ()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    find_package(Threads REQUIRED)
    enable_testing()
    foreach (target coro_instructions coro_instructions_check coro_instructions_allocations)
        add_executable(${target} benchmark/instructions.cpp)
        set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
        target_link_libraries(${target} PRIVATE coro Threads::Threads)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Werror -g -march=armv8-a -mtune=generic)
    endforeach ()
    target_include_directories(coro_instructions SYSTEM PRIVATE "${CORO_VALGRIND_INCLUDE_DIR}")
    target_compile_definitions(coro_instructions PRIVATE CORO_INSTRUCTIONS_CACHEGRIND)
    target_compile_definitions(coro_instructions_allocations PRIVATE CORO_INSTRUCTIONS_ALLOCATIONS)
    target_include_directories(coro_instructions_check PRIVATE test/detail)
    target_compile_definitions(coro_instructions_check PRIVATE CORO_INSTRUCTIONS_CHECK CORO_DEBUG_PROMISE_LEAK)
    add_test(NAME coro_instructions_check COMMAND coro_instructions_check --check)
    add_test(NAME coro_instructions_reader COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test/instructions_test.py")
    set_tests_properties(coro_instructions_reader PROPERTIES ENVIRONMENT
        "CORO_INSTRUCTIONS_BINARY=$<TARGET_FILE:coro_instructions>;CORO_ALLOCATIONS_BINARY=$<TARGET_FILE:coro_instructions_allocations>")
    set_tests_properties(coro_instructions_check coro_instructions_reader PROPERTIES TIMEOUT 120)
endif ()
