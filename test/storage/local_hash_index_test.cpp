#include "gtest/gtest.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/local_storage/local_hash_index.h"
#include "storage/overflow_file.h"

using namespace lbug::common;
using namespace lbug::storage;

bool isVisible(offset_t) {
    return true;
}

TEST(LocalHashIndexTests, LocalInserts) {
    BufferManager bm(":memory:", "", 256 * 1024 * 1024 /*bufferPoolSize*/,
        512 * 1024 * 1024 /*maxDBSize*/, nullptr, true);
    MemoryManager memoryManager(&bm, nullptr);
    auto overflowFile = std::make_unique<InMemOverflowFile>(memoryManager);
    auto* overflowFileHandle = overflowFile->addHandle();
    auto hashIndex =
        std::make_unique<LocalHashIndex>(memoryManager, PhysicalTypeID::INT64, overflowFileHandle);

    for (int64_t i = 0u; i < 100000; i++) {
        ASSERT_TRUE(hashIndex->insert(i, i * 2, isVisible));
    }
    for (int64_t i = 0u; i < 100000; i++) {
        ASSERT_FALSE(hashIndex->insert(i, i, isVisible));
    }

    for (int64_t i = 0u; i < 100000; i++) {
        hashIndex->delete_(i);
    }
    for (int64_t i = 0u; i < 100000; i++) {
        ASSERT_TRUE(hashIndex->insert(i, i, isVisible));
    }
}

std::string gen_random(const int len) {
    static const char alphanum[] = "0123456789"
                                   "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                   "abcdefghijklmnopqrstuvwxyz";
    std::string tmp_s;
    tmp_s.reserve(len);

    for (int i = 0; i < len; ++i) {
        tmp_s += alphanum[rand() % (sizeof(alphanum) - 1)];
    }

    return tmp_s;
}

TEST(LocalHashIndexTests, LocalStringInserts) {
    BufferManager bm(":memory:", "", 256 * 1024 * 1024 /*bufferPoolSize*/,
        512 * 1024 * 1024 /*maxDBSize*/, nullptr, true);
    MemoryManager memoryManager(&bm, nullptr);
    auto overflowFile = std::make_unique<InMemOverflowFile>(memoryManager);
    auto* overflowFileHandle = overflowFile->addHandle();
    auto hashIndex =
        std::make_unique<LocalHashIndex>(memoryManager, PhysicalTypeID::STRING, overflowFileHandle);

    std::vector<std::string> keys;
    for (int64_t i = 0u; i < 100; i++) {
        keys.push_back(gen_random(14));
        ASSERT_TRUE(hashIndex->insert(keys.back(), i * 2, isVisible));
    }
    for (int64_t i = 0u; i < 100; i++) {
        ASSERT_FALSE(hashIndex->insert(keys[i], i * 2, isVisible));
    }
}

TEST(LocalHashIndexTests, EmptyPartitionsAllocateOnlyOnInsertAndReleaseOnClear) {
    BufferManager bm(":memory:", "", 256 * 1024 * 1024, 512 * 1024 * 1024, nullptr, true);
    MemoryManager mm(&bm, nullptr);
    const auto baseline = bm.getNonEvictableMemory();
    HashIndexLocalStorage<int64_t> partition(mm, nullptr);
    offset_t result = 0;
    partition.reserveInserts(0);
    partition.reserveInserts(1);
    partition.reserveInserts(8192);
    EXPECT_EQ(HashIndexLocalLookupState::KEY_NOT_EXIST, partition.lookup(7, result, isVisible));
    EXPECT_FALSE(partition.discard(7));
    partition.deleteKey(7);
    EXPECT_EQ(HashIndexLocalLookupState::KEY_DELETED, partition.lookup(7, result, isVisible));
    EXPECT_EQ(-1, partition.getNetInserts());
    EXPECT_EQ(baseline, bm.getNonEvictableMemory());

    for (auto i = 0; i < 2; ++i) {
        ASSERT_TRUE(partition.insert(7, 42, isVisible));
        EXPECT_GT(bm.getNonEvictableMemory(), baseline);
        EXPECT_EQ(HashIndexLocalLookupState::KEY_FOUND, partition.lookup(7, result, isVisible));
        EXPECT_EQ(42u, result);
        EXPECT_EQ(1, partition.getNetInserts());
        partition.clear();
        EXPECT_FALSE(partition.hasUpdates());
        EXPECT_EQ(baseline, bm.getNonEvictableMemory());
    }
}

TEST(LocalHashIndexTests, LazyPartitionPreservesBulkAndDeleteOnlyCheckpoint) {
    BufferManager bm(":memory:", "", 256 * 1024 * 1024, 512 * 1024 * 1024, nullptr, true);
    MemoryManager mm(&bm, nullptr);
    HashIndexLocalStorage<int64_t> partition(mm, nullptr);
    partition.deleteKey(23);
    int64_t removed = 0;
    partition.applyLocalChanges([&](auto key) { removed = key; },
        [&](const auto& insertions) { EXPECT_TRUE(insertions.empty()); });
    EXPECT_EQ(23, removed);
    partition.clear();
    const auto baseline = bm.getNonEvictableMemory();
    partition.reserveSpaceForAppend(2);
    EXPECT_EQ(baseline, bm.getNonEvictableMemory());
    ASSERT_TRUE(partition.append(7, 42, isVisible));
    ASSERT_TRUE(partition.append(8, 43, isVisible));
    ASSERT_TRUE(partition.discard(7));
    offset_t value = 0;
    EXPECT_EQ(HashIndexLocalLookupState::KEY_NOT_EXIST, partition.lookup(7, value, isVisible));
    EXPECT_EQ(HashIndexLocalLookupState::KEY_FOUND, partition.lookup(8, value, isVisible));
    EXPECT_EQ(43u, value);
    EXPECT_EQ(1, partition.getNetInserts());
    EXPECT_FALSE(partition.discard(7));
    EXPECT_TRUE(partition.discard(8));
    EXPECT_FALSE(partition.hasUpdates());
    EXPECT_EQ(baseline, bm.getNonEvictableMemory());
}
