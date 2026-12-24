#include "support.hpp"

#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#define NEURA_TESTS_HAVE_PTHREAD 1
#elif defined(_WIN32)
#include "platform/windows.hpp"

#include <process.h>
#define NEURA_TESTS_HAVE_WIN32_THREAD 1
#endif

namespace {

// Runs every test registered for the suite and reports each failure.
int run_suite(int argc, char** argv) {
    using namespace neura::testing;
    if (argc != 3 && argc != 4) {
        std::cerr << "usage: neura_ir_tests <structure|verifier|behavior|concurrency> <source-dir> [test-name]\n";
        return 2;
    }
    const std::string suite = argv[1];
    const Environment environment{fs::canonical(argv[2])};
    library_root() = environment.source_dir / "stdlib";
    std::size_t run = 0;
    std::size_t failed = 0;
    for (const auto& test : registry()) {
        if (test.suite != suite || (argc == 4 && test.name != argv[3])) {
            continue;
        }
        ++run;
        const auto start = std::chrono::steady_clock::now();
        try {
            test.run(environment);
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
            std::cout << "PASS " << test.suite << '.' << test.name << " (" << elapsed.count() << " ms)\n";
        } catch (const std::exception& error) {
            ++failed;
            std::cout << "FAIL " << test.suite << '.' << test.name << "\n  " << error.what() << '\n';
        }
    }
    if (run == 0) {
        std::cerr << "no tests registered for suite '" << suite << "'\n";
        return 2;
    }
    std::cout << run - failed << " of " << run << " " << suite << " tests passed\n";
    return failed == 0 ? 0 : 1;
}

#ifdef NEURA_TESTS_HAVE_PTHREAD
void* run_on_thread(void* work) {
    (*static_cast<const std::function<void()>*>(work))();
    return nullptr;
}
#elif defined(NEURA_TESTS_HAVE_WIN32_THREAD)
unsigned __stdcall run_on_thread(void* work) {
    (*static_cast<const std::function<void()>*>(work))();
    return 0;
}
#endif

} // namespace

// The reference evaluator recurses on the native stack, once per evaluated
// call and expression, up to the call depth its tests allow (400). An
// instrumented build's frames are several times larger, so the process's
// default stack is not a bound the tests can rely on. The suites therefore run
// on threads whose stack size is set here. The pages are reserved, not
// committed, so a run that stays shallow pays nothing for it.
void neura::testing::on_deep_stacks(std::size_t count, const std::function<void()>& work) {
    [[maybe_unused]] constexpr unsigned stack_bytes = 1U << 30;
    [[maybe_unused]] void* const argument = const_cast<std::function<void()>*>(&work);
    std::size_t started = 0;
#ifdef NEURA_TESTS_HAVE_PTHREAD
    std::vector<pthread_t> threads(count);
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) == 0) {
        if (pthread_attr_setstacksize(&attributes, stack_bytes) == 0) {
            while (started < count && pthread_create(&threads[started], &attributes, run_on_thread, argument) == 0) {
                ++started;
            }
        }
        pthread_attr_destroy(&attributes);
    }
    for (std::size_t i = 0; i < started; ++i) pthread_join(threads[i], nullptr);
#elif defined(NEURA_TESTS_HAVE_WIN32_THREAD)
    // STACK_SIZE_PARAM_IS_A_RESERVATION makes the size the thread's reserve,
    // not its initial commit, as pthreads does.
    std::vector<HANDLE> threads;
    for (; started < count; ++started) {
        const auto thread =
            _beginthreadex(nullptr, stack_bytes, run_on_thread, argument, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (thread == 0) break;
        threads.push_back(reinterpret_cast<HANDLE>(thread));
    }
    for (const auto thread : threads) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
#endif
    if (started == 0) work();
}

// Usage: neura_ir_tests <suite> <source-dir> [test-name]
int main(int argc, char** argv) {
    int status = 2;
    neura::testing::on_deep_stacks(1, [&] {
        try {
            status = run_suite(argc, argv);
        } catch (const std::exception& error) {
            std::cerr << "neura tests: " << error.what() << '\n';
        }
    });
    return status;
}
