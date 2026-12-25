// Dedicated BM_MALLOC=1 unit tests for header-only PageState ordering and locking.
// Compiled standalone with -DBM_MALLOC=1 (without linking liblbug.a) so it runs in default
// mmap builds too without ODR conflicts.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <stdexcept>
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

TEST(BmMallocPageStateTest, ReaderGuardUnwindsOnThrow) {
    PageState state;
    ASSERT_TRUE(state.tryLock(state.getStateAndVersion()));
    ASSERT_NE(state.allocatePage(64), nullptr);
    state.unlock();

    const auto snap = state.getStateAndVersion();
    EXPECT_THROW(
        {
            PageState::ReaderGuard guard(state);
            ASSERT_EQ(state.getReaderCount(), 1u);
            ASSERT_NE(guard.acquireFrame(snap), nullptr);
            throw std::runtime_error("synthetic callback throw");
        },
        std::runtime_error);
    EXPECT_EQ(state.getReaderCount(), 0u);
    ASSERT_TRUE(state.tryLock(state.getStateAndVersion()));
    state.resetToEvicted();
}

// Review follow-up for BM_MALLOC reader lifetime:
// Coordinated pause between the initial UNLOCKED state read and reader registration.
// While the reader is paused, a concurrent remover locks the page, observes readerCount == 0,
// and frees the page via resetToEvicted(). Once the reader resumes and registers ReaderGuard,
// acquireFrame() must observe the state/version change and return nullptr instead of returning a
// stale/freed buffer.
TEST(BmMallocPageStateTest, CoordinatedPauseBetweenStateReadAndReaderRegistration) {
    PageState state;
    ASSERT_TRUE(state.tryLock(state.getStateAndVersion()));
    auto* buf = state.allocatePage(64);
    ASSERT_NE(buf, nullptr);
    std::memset(buf, 0xAB, 64);
    state.unlock();

    std::atomic<bool> pausedAfterStateRead{false};
    std::atomic<bool> resumeReader{false};
    uint8_t* acquiredAfterPause = buf;

    std::thread reader([&] {
        const auto currStateAndVersion = state.getStateAndVersion();
        ASSERT_EQ(PageState::getState(currStateAndVersion), PageState::UNLOCKED);
        pausedAfterStateRead.store(true, std::memory_order_release);
        while (!resumeReader.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        PageState::ReaderGuard guard(state);
        acquiredAfterPause = guard.acquireFrame(currStateAndVersion);
    });

    while (!pausedAfterStateRead.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    // Remover locks the page, sees zero readers, and frees the page while reader is paused.
    const auto removerSnap = state.getStateAndVersion();
    ASSERT_TRUE(state.tryLock(removerSnap));
    ASSERT_EQ(state.getReaderCount(), 0u);
    state.resetToEvicted();

    resumeReader.store(true, std::memory_order_release);
    reader.join();

    EXPECT_EQ(acquiredAfterPause, nullptr);
    EXPECT_EQ(state.getReaderCount(), 0u);
    EXPECT_EQ(state.getState(), PageState::EVICTED);
}

// Companion interleaving: reader registers ReaderGuard and acquires the frame BEFORE the remover
// takes LOCKED. The remover must observe readerCount > 0 and wait until the callback completes
// and ~ReaderGuard() runs before resetting the buffer.
TEST(BmMallocPageStateTest, RemoverWaitsForRegisteredReaderGuardBeforeFreeingPage) {
    PageState state;
    ASSERT_TRUE(state.tryLock(state.getStateAndVersion()));
    auto* buf = state.allocatePage(64);
    ASSERT_NE(buf, nullptr);
    std::memset(buf, 0xCD, 64);
    state.unlock();

    std::atomic<bool> readerActive{false};
    std::atomic<bool> readerDone{false};
    std::atomic<bool> removerStarted{false};
    std::atomic<bool> freedBeforeReaderDone{false};
    std::atomic<bool> sawCorruptedBytes{false};

    std::thread reader([&] {
        const auto currStateAndVersion = state.getStateAndVersion();
        PageState::ReaderGuard guard(state);
        auto* frame = guard.acquireFrame(currStateAndVersion);
        if (frame == nullptr) {
            sawCorruptedBytes.store(true, std::memory_order_release);
            return;
        }
        readerActive.store(true, std::memory_order_release);
        while (!removerStarted.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (frame[0] != 0xCD || frame[63] != 0xCD) {
            sawCorruptedBytes.store(true, std::memory_order_release);
        }
        readerDone.store(true, std::memory_order_release);
    });

    while (!readerActive.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    const auto removerSnap = state.getStateAndVersion();
    ASSERT_TRUE(state.tryLock(removerSnap));
    removerStarted.store(true, std::memory_order_release);
    while (state.getReaderCount() > 0) {
        std::this_thread::yield();
    }
    if (!readerDone.load(std::memory_order_acquire)) {
        freedBeforeReaderDone.store(true, std::memory_order_release);
    }
    state.resetToEvicted();
    reader.join();

    EXPECT_FALSE(freedBeforeReaderDone.load(std::memory_order_acquire));
    EXPECT_FALSE(sawCorruptedBytes.load(std::memory_order_acquire));
    EXPECT_EQ(state.getReaderCount(), 0u);
    EXPECT_EQ(state.getState(), PageState::EVICTED);
}

TEST(BmMallocPageStateTest, ResetToEvictedClearsDirtyBit) {
    PageState state;
    ASSERT_TRUE(state.tryLock(state.getStateAndVersion()));
    ASSERT_NE(state.allocatePage(64), nullptr);
    const auto versionBeforeDirty = PageState::getVersion(state.getStateAndVersion());
    state.setDirty();
    ASSERT_TRUE(state.isDirty());

    state.resetToEvicted();
    const auto afterEvict = state.getStateAndVersion();
    EXPECT_EQ(PageState::getState(afterEvict), PageState::EVICTED);
    EXPECT_FALSE(state.isDirty());
    EXPECT_EQ(state.getPage(), nullptr);
    EXPECT_EQ(PageState::getVersion(afterEvict), versionBeforeDirty + 1);

    // Rollover boundary: incrementing the maximum 55-bit version ((1ULL << 55) - 1) must wrap
    // cleanly to 0 without carrying into bit 55 (DIRTY_MASK).
    constexpr uint64_t kMaxCleanVersion = (uint64_t{1} << 55) - 1;
    constexpr uint64_t kDirtyBit = uint64_t{1} << 55;
    for (const uint64_t input :
        {(PageState::LOCKED << 56) | kMaxCleanVersion,
            (PageState::LOCKED << 56) | kDirtyBit | kMaxCleanVersion}) {
        const auto rolled = PageState::nextEvictedStateAndVersion(input);
        EXPECT_EQ(PageState::getState(rolled), PageState::EVICTED);
        EXPECT_EQ(rolled & kDirtyBit, 0u);
        EXPECT_EQ(PageState::getVersion(rolled), 0u);
    }
}

} // namespace
