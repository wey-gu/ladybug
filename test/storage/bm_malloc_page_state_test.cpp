// Dedicated BM_MALLOC=1 unit tests for header-only PageState ordering and locking.
// Compiled standalone with -DBM_MALLOC=1 (without linking liblbug.a) so it runs in default
// mmap builds too without ODR conflicts.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

#include "gtest/gtest.h"
#include "storage/buffer_manager/page_state.h"

static_assert(BM_MALLOC == 1, "bm_malloc_page_state_test must be compiled with BM_MALLOC=1");

using lbug::storage::PageState;

namespace {

TEST(BmMallocPageStateTest, SpinLockWaitsWhileLocked) {
    PageState state;
    ASSERT_TRUE(state.tryLock(state.getStateAndVersion()));
    state.unlock();

    const auto unlockedSnapshot = state.getStateAndVersion();
    ASSERT_EQ(PageState::getState(unlockedSnapshot), PageState::UNLOCKED);
    ASSERT_TRUE(state.tryLock(unlockedSnapshot));

    std::atomic<bool> started{false};
    std::atomic<bool> acquired{false};
    std::thread contender([&] {
        started.store(true, std::memory_order_release);
        state.spinLock(unlockedSnapshot);
        acquired.store(true, std::memory_order_release);
        state.unlock();
    });

    while (!started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const bool acquiredWhileLocked = acquired.load(std::memory_order_acquire);

    state.unlock();
    contender.join();

    EXPECT_FALSE(acquiredWhileLocked) << "spinLock returned while Thread A held LOCKED";
    EXPECT_TRUE(acquired.load(std::memory_order_acquire));
}

// Regression test for P1 #2:
// With BM_MALLOC=1, resetToEvicted() must finish page.reset() BEFORE publishing EVICTED.
// Otherwise a concurrent pin() can acquire the newly published EVICTED state, allocate a fresh
// buffer, and have the first thread's delayed page.reset() destroy the newly allocated buffer.
TEST(BmMallocPageStateTest, ResetToEvictedClearsPageBeforePublishingEvicted) {
    constexpr int kRounds = 4000;
    constexpr uint64_t kPageSize = 64;
    PageState state;

    for (int round = 0; round < kRounds; ++round) {
        // Prepare a LOCKED page with an allocated buffer.
        const auto cur = state.getStateAndVersion();
        ASSERT_TRUE(state.tryLock(cur));
        auto* oldBuf = state.allocatePage(kPageSize);
        ASSERT_NE(oldBuf, nullptr);
        std::memset(oldBuf, 0x11, kPageSize);

        std::atomic<bool> pinnerReady{false};
        std::atomic<bool> sawCorruptedOrNull{false};

        std::thread pinner([&] {
            pinnerReady.store(true, std::memory_order_release);
            // Spin until EVICTED is published, immediately acquire LOCKED and allocate a new page.
            while (true) {
                const auto s = state.getStateAndVersion();
                if (PageState::getState(s) == PageState::EVICTED && state.tryLock(s)) {
                    if (state.getPage() != nullptr) {
                        sawCorruptedOrNull.store(true, std::memory_order_release);
                    }
                    auto* newBuf = state.allocatePage(kPageSize);
                    if (newBuf == nullptr) {
                        sawCorruptedOrNull.store(true, std::memory_order_release);
                    } else {
                        std::memset(newBuf, 0x5A, kPageSize);
                        // Give the evictor thread a window to execute any post-publish page.reset().
                        std::this_thread::yield();
                        if (state.getPage() != newBuf || state.getPage()[0] != 0x5A) {
                            sawCorruptedOrNull.store(true, std::memory_order_release);
                        }
                    }
                    state.resetToEvicted();
                    return;
                }
            }
        });

        while (!pinnerReady.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        state.resetToEvicted();
        pinner.join();

        ASSERT_FALSE(sawCorruptedOrNull.load(std::memory_order_acquire))
            << "resetToEvicted() clobbered concurrently allocated BM_MALLOC page on round " << round;
    }
}

} // namespace
