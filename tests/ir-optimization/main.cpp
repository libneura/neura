#include "support.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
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

// One of `count` parts of a suite: every count-th of its tests, from the index-th one on (`index` counts from 1).
// Each test is in exactly one part, and one part of one is the whole suite.
struct Part {
    std::size_t index = 1;
    std::size_t count = 1;
};

// Reads "i/n" with 1 <= i <= n.
bool read_part(std::string_view text, Part& part) {
    const auto slash = text.find('/');
    if (slash == std::string_view::npos) return false;
    const auto number = [](std::string_view digits, std::size_t& value) {
        const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        return !digits.empty() && error == std::errc{} && end == digits.data() + digits.size();
    };
    return number(text.substr(0, slash), part.index) && number(text.substr(slash + 1), part.count) &&
           part.index >= 1 && part.index <= part.count;
}

// Runs every test registered for the suite and reports each failure.
int run_suite(int argc, char** argv) {
    using namespace neura::testing;
    // "--part=i/n" runs one part of what the other arguments choose, and "--list" names the tests instead of
    // running them.
    Part part;
    bool divided = false;
    bool listing = false;
    while (argc > 3 && std::string_view(argv[argc - 1]).starts_with("--")) {
        const std::string_view option = argv[--argc];
        constexpr std::string_view part_option = "--part=";
        if (option == "--list" && !listing) {
            listing = true;
        } else if (option.starts_with(part_option) && !divided && read_part(option.substr(part_option.size()), part)) {
            divided = true;
        } else {
            std::cerr << "'" << option << "' is neither --list nor --part=i/n with i from 1 to n, or is repeated\n";
            return 2;
        }
    }
    // "-name" arguments leave tests out, for an entry whose suite has tests in entries of their own.
    const bool excluding = argc > 3 && argv[3][0] == '-';
    if (argc < 3 || (argc > 4 && !excluding)) {
        std::cerr << "usage: neura_ir_tests <structure|verifier|behavior|concurrency> <source-dir> "
                     "[test-name | -test-name...] [--part=i/n] [--list]\n";
        return 2;
    }
    const std::string suite = argv[1];
    std::set<std::string> excluded;
    for (int i = 3; excluding && i < argc; ++i) {
        const std::string name = argv[i][0] == '-' ? argv[i] + 1 : "";
        const auto known = std::any_of(registry().begin(), registry().end(), [&](const TestCase& test) {
            return test.suite == suite && test.name == name;
        });
        if (!known || !excluded.insert(name).second) {
            std::cerr << "'" << argv[i] << "' does not leave out one test of suite '" << suite << "'\n";
            return 2;
        }
    }
    const Environment environment{fs::canonical(argv[2])};
    library_root() = environment.source_dir / "stdlib";
    std::size_t chosen = 0;
    std::size_t run = 0;
    std::size_t failed = 0;
    for (const auto& test : registry()) {
        if (test.suite != suite || (argc == 4 && !excluding && test.name != argv[3]) ||
            excluded.contains(test.name)) {
            continue;
        }
        if (chosen++ % part.count != part.index - 1) continue;
        ++run;
        if (listing) {
            std::cout << test.name << '\n';
            continue;
        }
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
        std::cerr << "no tests registered for suite '" << suite << "'" << (divided ? " in this part" : "") << '\n';
        return 2;
    }
    if (listing) return 0;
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

// Usage: neura_ir_tests <suite> <source-dir> [test-name | -test-name...] [--part=i/n] [--list]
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
