#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "../include/ThreadPool.h"

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {
template <typename Pred>
bool wait_until(Pred pred, std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}
} // namespace

int main() {
    // --- A: enqueued jobs run ---
    {
        ThreadPool pool(2);
        std::atomic<int> ran{0};
        CHECK(pool.enqueue([&] { ++ran; }));  // asserts the accepted/true contract
        for (int i = 1; i < 8; ++i) pool.enqueue([&] { ++ran; });
        CHECK(wait_until([&] { return ran.load() == 8; },
                         std::chrono::milliseconds(2000)));
    }

    // --- B: two workers genuinely run concurrently ---
    // Each job sets its flag then waits (bounded) for the other's flag;
    // a serial pool could never let both complete.
    {
        ThreadPool pool(2);
        std::atomic<bool> aInside{false};
        std::atomic<bool> bInside{false};
        std::atomic<int> done{0};
        auto meet = [&](std::atomic<bool>& mine, std::atomic<bool>& other) {
            mine = true;
            wait_until([&] { return other.load(); },
                       std::chrono::milliseconds(2000));
            if (other.load()) ++done;
        };
        pool.enqueue([&] { meet(aInside, bInside); });
        pool.enqueue([&] { meet(bInside, aInside); });
        CHECK(wait_until([&] { return done.load() == 2; },
                         std::chrono::milliseconds(3000)));
    }

    // --- C: shutdown finishes in-flight work, discards queued work ---
    {
        ThreadPool pool(1);
        std::atomic<int> ran{0};
        pool.enqueue([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            ++ran;
        });
        for (int i = 0; i < 10; ++i) pool.enqueue([&] { ++ran; });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // worker is inside job 1
        pool.shutdown();
        CHECK(ran.load() == 1);
        pool.shutdown();  // idempotent
        CHECK(pool.enqueue([&] { ++ran; }) == false);  // discarded, no crash
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(ran.load() == 1);
    }

    if (failures == 0) std::printf("thread_pool_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
