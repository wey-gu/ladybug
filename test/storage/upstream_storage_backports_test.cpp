// Regression tests for high-risk upstream LadybugDB/ladybug storage bugfixes backported to
// rust_Port (storage version 39, format-preserving).
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "common/constants.h"
#include "common/exception/buffer_manager.h"
#include "common/exception/io.h"
#include "common/exception/storage.h"
#include "common/file_system/local_file_system.h"
#include "common/file_system/virtual_file_system.h"
#include "common/types/types.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "miniz_wrapper.hpp"
#include "processor/result/flat_tuple.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/buffer_manager/page_state.h"
#include "storage/compression/compression.h"
#include "storage/compression/float_compression.h"
#include "storage/disk_array_collection.h"
#include "storage/page_manager.h"
#include "storage/predicate/constant_predicate.h"
#include "storage/storage_manager.h"
#include "storage/table/column.h"
#include "storage/table/column_chunk.h"
#include "storage/table/column_chunk_data.h"
#include "storage/table/column_chunk_metadata.h"
#include "storage/table/column_chunk_stats.h"
#include "storage/table/dictionary_chunk.h"
#include "storage/table/string_chunk_data.h"
#include "storage/table/string_column.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace testing {
namespace {

class UpstreamStorageBackportsTest : public ::testing::Test {
public:
    void SetUp() override {
        const auto uniqueSuffix =
            std::to_string(std::random_device{}()) + "-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        const auto candidate = std::filesystem::temp_directory_path() /
                               ("lbug-upstream-backports-" + uniqueSuffix);
        ASSERT_TRUE(std::filesystem::create_directory(candidate));
        testDirectory = candidate;
        databasePath = (testDirectory / "graph.lbug").string();
        reopen();
    }

    void TearDown() override {
        conn.reset();
        database.reset();
        std::error_code error;
        if (!testDirectory.empty()) {
            std::filesystem::remove_all(testDirectory, error);
        }
    }

protected:
    void reopen() {
        conn.reset();
        database.reset();
        database = std::make_unique<main::Database>(databasePath, testConfig);
        conn = std::make_unique<main::Connection>(database.get());
    }

    void execOk(const std::string& query) {
        auto res = conn->query(query);
        ASSERT_TRUE(res->isSuccess()) << "Query failed: " << query << "\n"
                                      << res->getErrorMessage();
    }

    std::vector<std::string> queryRows(const std::string& query) {
        auto res = conn->query(query);
        EXPECT_TRUE(res->isSuccess()) << "Query failed: " << query << "\n"
                                      << res->getErrorMessage();
        std::vector<std::string> rows;
        if (!res->isSuccess()) {
            return rows;
        }
        while (res->hasNext()) {
            rows.push_back(res->getNext()->toString());
        }
        return rows;
    }

    std::unique_ptr<main::Database> database;
    std::unique_ptr<main::Connection> conn;
    std::string databasePath;
    std::filesystem::path testDirectory;
    main::SystemConfig testConfig{64 * 1024 * 1024 /*bufferPoolSize*/, 2 /*maxNumThreads*/};
};

// Backport regression for LadybugDB/ladybug#1786 (1437dd4f1c + fd8fb41ffd):
// collectPersistentUpdatesInRegion passed rightCSROffset - leftCSROffset + 1 instead of
// rightCSROffset - leftCSROffset, flagging empty CSR regions before an updated rel and
// repacking CSR offsets without rewriting untouched columns.
TEST_F(UpstreamStorageBackportsTest, CsrRelSetBeforeEmptyRegionsPreservesOtherRels) {
    execOk("CREATE NODE TABLE Src (id INT64, PRIMARY KEY (id));");
    execOk("CREATE NODE TABLE Dst (id INT64, PRIMARY KEY (id));");
    execOk("CREATE REL TABLE E (FROM Src TO Dst, valid_from TIMESTAMP, valid_until TIMESTAMP);");
    execOk("UNWIND range(0, 4095) AS i CREATE (:Src {id: i});");
    execOk("CREATE (:Dst {id: 1}), (:Dst {id: 2});");
    // Src 2048 and 3072 are the first nodes of CSR leaf regions 2 and 3; regions 0 and 1 are empty.
    execOk("MATCH (a:Src {id: 2048}), (b:Dst {id: 1}) "
           "CREATE (a)-[:E {valid_from: timestamp('2025-03-01 10:00:00')}]->(b);");
    execOk("MATCH (a:Src {id: 3072}), (b:Dst {id: 2}) "
           "CREATE (a)-[:E {valid_from: timestamp('2025-04-01 10:00:00')}]->(b);");
    execOk("CHECKPOINT;");
    execOk("MATCH (a:Src {id: 2048})-[r:E]->(b:Dst {id: 1}) "
           "SET r.valid_until = timestamp('2026-12-04 01:35:00');");
    execOk("CHECKPOINT;");

    const std::vector<std::string> expected = {
        "2048|1|2025-03-01 10:00:00|2026-12-04 01:35:00\n",
        "3072|2|2025-04-01 10:00:00|\n",
    };
    const std::string fwdQuery =
        "MATCH (a:Src)-[r:E]->(b:Dst) HINT (a JOIN r) JOIN b "
        "RETURN a.id, b.id, r.valid_from, r.valid_until ORDER BY a.id;";
    const std::string bwdQuery =
        "MATCH (a:Src)-[r:E]->(b:Dst) HINT (b JOIN r) JOIN a "
        "RETURN a.id, b.id, r.valid_from, r.valid_until ORDER BY a.id;";
    EXPECT_EQ(queryRows(fwdQuery), expected);
    EXPECT_EQ(queryRows(bwdQuery), expected);

    reopen();
    EXPECT_EQ(queryRows(fwdQuery), expected);
    EXPECT_EQ(queryRows(bwdQuery), expected);
}

// Backport regression for LadybugDB/ladybug 4ca22377b8:
// Column::updateStatistics used `else if` for min after updating max, so a single checkpointed
// write that widened both min and max left min stale and caused zone-map pruning to skip rows.
TEST_F(UpstreamStorageBackportsTest, ZoneMapUpdateWidensBothMinAndMaxBounds) {
    execOk("CREATE NODE TABLE T(id INT64 PRIMARY KEY, v INT64, d DOUBLE);");
    execOk("CREATE (:T {id: 1, v: 1, d: 1.5}), (:T {id: 2, v: 1000, d: 1000.5});");
    execOk("CHECKPOINT;");
    execOk("MATCH (t:T) SET t.v = CASE WHEN t.id = 1 THEN 0 ELSE 1023 END, "
           "t.d = CASE WHEN t.id = 1 THEN -0.5 ELSE 2000.5 END;");
    execOk("CHECKPOINT;");

    EXPECT_EQ(queryRows("MATCH (t:T) WHERE t.v = 0 RETURN t.id;"),
        (std::vector<std::string>{"1\n"}));
    EXPECT_EQ(queryRows("MATCH (t:T) WHERE t.v < 1 RETURN t.id;"),
        (std::vector<std::string>{"1\n"}));
    EXPECT_EQ(queryRows("MATCH (t:T) WHERE t.v = 1023 RETURN t.id;"),
        (std::vector<std::string>{"2\n"}));
    EXPECT_EQ(queryRows("MATCH (t:T) WHERE t.d < 0.0 RETURN t.id;"),
        (std::vector<std::string>{"1\n"}));
    EXPECT_EQ(queryRows("MATCH (t:T) WHERE t.d > 1500.0 RETURN t.id;"),
        (std::vector<std::string>{"2\n"}));
}

// Backport regression for LadybugDB/ladybug#1540 (dfb5310ff5):
// patchFloatExceptions queried the selection filter with startOffsetInResult + exceptionOffset
// instead of read-relative exceptionOffset, leaving exceptions in later segments as 0.0.
TEST_F(UpstreamStorageBackportsTest, AlpExceptionsUnderFilteredCrossSegmentScan) {
    auto* mm = database->getMemoryManager();
    auto* sm = database->getStorageManager();
    PageManager pageManager{sm->getDataFH()};
    Column col{"alp_v", LogicalType::DOUBLE(), sm->getDataFH(), mm, &sm->getShadowFile(),
        true /*enableCompression*/, false /*requireNullColumn*/};

    // Build two ALP-compressed segments (512 values each) where segment 1 has an ALP exception
    // at local offset 10 (combined offset 522).
    auto makeAlpSegment = [&](bool withExceptionAt10) {
        auto seg = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::DOUBLE(),
            true /*enableCompression*/, 512, ResidencyState::IN_MEMORY, false /*hasNullData*/);
        for (uint64_t i = 0; i < 512; ++i) {
            double val = static_cast<double>(i + 1) * 0.5;
            if (withExceptionAt10 && i == 10) {
                val = 0.015123456789123;
            }
            seg->setValue<double>(val, i);
        }
        seg->setNumValues(512);
        seg->flush(pageManager);
        return seg;
    };

    auto seg0 = makeAlpSegment(false);
    auto seg1 = makeAlpSegment(true);
    ASSERT_EQ(seg1->getMetadata().compMeta.compression, CompressionType::ALP);
    ASSERT_GT(seg1->getMetadata().compMeta.floatMetadata()->exceptionCount, 0u);

    ChunkState state;
    state.column = &col;
    state.segmentStates.resize(2);
    seg0->initializeScanState(state.segmentStates[0], &col);
    seg1->initializeScanState(state.segmentStates[1], &col);

    // Scan offsets [500, 540) across the segment boundary (seg0: 12 values -> startOffsetInResult=12
    // for seg1). Select position 22 in the result vector (offset 522 = seg1 local offset 10).
    auto chunkState = std::make_shared<DataChunkState>();
    ValueVector result{LogicalType::DOUBLE(), mm, chunkState};
    auto& sel = chunkState->getSelVectorUnsafe();
    sel.getMutableBuffer()[0] = 22;
    sel.setToFiltered(1);
    // Pre-fill slot 22 with 0.0 to detect unpatched ALP exception.
    result.setValue<double>(0.0, 22);

    col.scan(state, 500 /*startRow*/, 40 /*numRows*/, &result, 0 /*offsetInVector*/);
    EXPECT_DOUBLE_EQ(result.getValue<double>(22), 0.015123456789123);
}

// Backport regression for LadybugDB/ladybug#1043 (c8ed6c266c) and #1447 (da7ee5af36 + 435a27c94a):
// Float chunks containing NaN or mixed -0.0/0.0, and integer chunks with mismatched min==max,
// must never collapse to CONSTANT compression.
TEST_F(UpstreamStorageBackportsTest, FloatNaNAndNegativeZeroSurviveCheckpoint) {
    execOk("CREATE NODE TABLE T(k INT64, d DOUBLE, PRIMARY KEY(k));");
    execOk("COPY T FROM (UNWIND range(1, 5) AS k RETURN k, "
           "CASE WHEN k = 1 THEN CAST('nan' AS DOUBLE) ELSE k * 1.5 END AS d);");
    execOk("CHECKPOINT;");
    reopen();
    auto rows = queryRows("MATCH (t:T) RETURN t.k, t.d ORDER BY t.k;");
    ASSERT_EQ(rows.size(), 5u);
    EXPECT_EQ(rows[1], "2|3.000000\n");
    EXPECT_EQ(rows[2], "3|4.500000\n");
    EXPECT_EQ(rows[3], "4|6.000000\n");
    EXPECT_EQ(rows[4], "5|7.500000\n");

    execOk("CREATE NODE TABLE R(k INT64, d DOUBLE, PRIMARY KEY(k));");
    execOk("COPY R FROM (UNWIND range(1, 5) AS k RETURN k, "
           "CASE WHEN k = 3 THEN CAST('nan' AS DOUBLE) ELSE 5.0 END AS d);");
    execOk("CHECKPOINT;");
    reopen();
    auto rRows = queryRows("MATCH (t:R) RETURN t.k, t.d ORDER BY t.k;");
    ASSERT_EQ(rRows.size(), 5u);
    EXPECT_EQ(rRows[0], "1|5.000000\n");
    EXPECT_TRUE(rRows[2].find("nan") != std::string::npos ||
                rRows[2].find("NaN") != std::string::npos)
        << "Expected NaN at row 3, got: " << rRows[2];

    execOk("CREATE NODE TABLE AllNaNFloat(k INT64, f FLOAT, PRIMARY KEY(k));");
    execOk("COPY AllNaNFloat FROM (UNWIND range(1, 2) AS k RETURN k, CAST('nan' AS FLOAT) AS f);");
    execOk("CHECKPOINT;");
    reopen();

    // Verify zone-map pruning matches row-level evaluation for both mixed-NaN DOUBLE and all-NaN
    // FLOAT chunks across all comparison operators. Leave enable_zone_map=true afterward.
    const std::vector<std::string> allFive = {"1\n", "2\n", "3\n", "4\n", "5\n"};
    const std::vector<std::string> finiteFour = {"1\n", "2\n", "4\n", "5\n"};
    const std::vector<std::string> nanOnly = {"3\n"};
    const std::vector<std::string> allTwo = {"1\n", "2\n"};
    const std::vector<std::string> emptyRows = {};
    for (const auto* setting : {"CALL enable_zone_map=false;", "CALL enable_zone_map=true;"}) {
        execOk(setting);
        EXPECT_EQ(queryRows("MATCH (t:R) WHERE 5.0 < t.d RETURN t.k ORDER BY t.k;"), nanOnly)
            << setting;
        EXPECT_EQ(queryRows("MATCH (t:R) WHERE 6.0 <= t.d RETURN t.k ORDER BY t.k;"), nanOnly)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:AllNaNFloat) WHERE CAST(5.0 AS FLOAT) < t.f RETURN t.k ORDER BY t.k;"),
            allTwo)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:AllNaNFloat) WHERE CAST(5.0 AS FLOAT) <= t.f RETURN t.k ORDER BY t.k;"),
            allTwo)
            << setting;
        EXPECT_EQ(queryRows("MATCH (t:R) WHERE t.d <> 5.0 RETURN t.k ORDER BY t.k;"), nanOnly)
            << setting;
        EXPECT_EQ(queryRows("MATCH (t:R) WHERE t.d < 5.0 RETURN t.k ORDER BY t.k;"), nanOnly)
            << setting;
        EXPECT_EQ(queryRows("MATCH (t:R) WHERE t.d <= 4.0 RETURN t.k ORDER BY t.k;"), nanOnly)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:R) WHERE t.d < CAST('nan' AS DOUBLE) RETURN t.k ORDER BY t.k;"),
            allFive)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:R) WHERE t.d <= CAST('nan' AS DOUBLE) RETURN t.k ORDER BY t.k;"),
            allFive)
            << setting;
        EXPECT_EQ(queryRows("MATCH (t:R) WHERE t.d = 5.0 RETURN t.k ORDER BY t.k;"), finiteFour)
            << setting;
        EXPECT_EQ(queryRows("MATCH (t:R) WHERE t.d > 5.0 RETURN t.k ORDER BY t.k;"), emptyRows)
            << setting;
        EXPECT_EQ(queryRows("MATCH (t:R) WHERE t.d >= 6.0 RETURN t.k ORDER BY t.k;"), emptyRows)
            << setting;

        EXPECT_EQ(
            queryRows("MATCH (t:AllNaNFloat) WHERE t.f <> CAST(5.0 AS FLOAT) RETURN t.k ORDER BY t.k;"),
            allTwo)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:AllNaNFloat) WHERE t.f < CAST(5.0 AS FLOAT) RETURN t.k ORDER BY t.k;"),
            allTwo)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:AllNaNFloat) WHERE t.f <= CAST(5.0 AS FLOAT) RETURN t.k ORDER BY t.k;"),
            allTwo)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:AllNaNFloat) WHERE t.f = CAST(5.0 AS FLOAT) RETURN t.k ORDER BY t.k;"),
            emptyRows)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:AllNaNFloat) WHERE t.f > CAST(5.0 AS FLOAT) RETURN t.k ORDER BY t.k;"),
            emptyRows)
            << setting;
        EXPECT_EQ(
            queryRows("MATCH (t:AllNaNFloat) WHERE t.f >= CAST(5.0 AS FLOAT) RETURN t.k ORDER BY t.k;"),
            emptyRows)
            << setting;
    }

    // Direct metadata test for mixed -0.0 and +0.0 (equal under ==, distinct bitwise).
    const std::vector<double> mixedZero = {-0.0, 0.0, -0.0, 0.0};
    const std::span<const uint8_t> zeroBytes{
        reinterpret_cast<const uint8_t*>(mixedZero.data()), mixedZero.size() * sizeof(double)};
    auto floatAlg = std::make_shared<FloatCompression<double>>();
    const auto zeroMeta = GetCompressionMetadata(floatAlg, LogicalType::DOUBLE())(
        zeroBytes, mixedZero.size(), StorageValue(0.0), StorageValue(0.0));
    EXPECT_NE(zeroMeta.compMeta.compression, CompressionType::CONSTANT);

    // Direct metadata test for forced false-constant integer (gh-1447).
    const std::vector<uint8_t> nonConstBytes = {7, 7, 7, 9, 7};
    auto intAlg = std::make_shared<IntegerBitpacking<uint8_t>>();
    const auto intMeta = GetCompressionMetadata(intAlg, LogicalType::UINT8())(
        nonConstBytes, nonConstBytes.size(), StorageValue(uint8_t{7}), StorageValue(uint8_t{7}));
    EXPECT_EQ(intMeta.compMeta.compression, CompressionType::UNCOMPRESSED);
    EXPECT_GT(intMeta.getNumPages(), 0u);
}

// Backport regression for LadybugDB/ladybug#1162 (34042ac724) and mem#7371:
// Checkpointing node/rel tables after dropping a middle column indexed positional checkpoint
// arrays by columnID instead of loop index i.
TEST_F(UpstreamStorageBackportsTest, CheckpointInsertUpdateAndRelAfterDropMiddleColumn) {
    execOk("CREATE NODE TABLE P(id INT64 PRIMARY KEY, a INT64, b INT64, c STRING);");
    execOk("CREATE (:P {id: 1, a: 1, b: 1, c: 'one'});");
    execOk("CHECKPOINT;");
    execOk("ALTER TABLE P DROP a;");
    execOk("CREATE (:P {id: 2, b: 2, c: 'two'});");
    execOk("MATCH (p:P {id: 1}) SET p.b = 10, p.c = 'ten';");
    execOk("CHECKPOINT;");
    reopen();
    EXPECT_EQ(queryRows("MATCH (p:P) RETURN p.id, p.b, p.c ORDER BY p.id;"),
        (std::vector<std::string>{"1|10|ten\n", "2|2|two\n"}));

    // Also test relationship table with dropped middle property.
    execOk("CREATE REL TABLE K(FROM P TO P, a INT64, b INT64, c STRING);");
    execOk("CREATE (:P {id: 3, b: 3, c: 'three'});");
    execOk("MATCH (x:P {id: 1}), (y:P {id: 2}) CREATE (x)-[:K {a: 1, b: 1, c: 'one'}]->(y);");
    execOk("CHECKPOINT;");
    execOk("ALTER TABLE K DROP a;");
    execOk("MATCH (x:P {id: 2}), (y:P {id: 3}) CREATE (x)-[:K {b: 2, c: 'two'}]->(y);");
    execOk("MATCH ()-[k:K]->() WHERE k.b = 1 SET k.c = 'uno';");
    execOk("CHECKPOINT;");
    reopen();
    EXPECT_EQ(queryRows("MATCH (x:P)-[k:K]->(y:P) RETURN x.id, y.id, k.b, k.c ORDER BY x.id;"),
        (std::vector<std::string>{"1|2|1|uno\n", "2|3|2|two\n"}));

    // Also test flushEmpty after deleting all rows post-DROP COLUMN.
    execOk("MATCH (p:P) DETACH DELETE p;");
    execOk("CHECKPOINT;");
    execOk("CREATE (:P {id: 4, b: 4, c: 'four'});");
    execOk("CHECKPOINT;");
    reopen();
    EXPECT_EQ(queryRows("MATCH (p:P) RETURN p.id, p.b, p.c;"),
        (std::vector<std::string>{"4|4|four\n"}));
}

// Backport regression for LadybugDB/ladybug#992 (5fa9a95c64 + 2f956e7504):
// Corrupt string dictionary offsets must fail closed with StorageException in Release builds
// instead of underflowing unsigned length subtraction.
TEST_F(UpstreamStorageBackportsTest, DictionaryChunkRejectsNonMonotonicAndOutOfRangeOffsets) {
    auto* mm = database->getMemoryManager();
    auto dict = std::make_unique<DictionaryChunk>(*mm, 8 /*capacity*/, true /*enableCompression*/,
        ResidencyState::IN_MEMORY);
    dict->appendString("hello");
    dict->appendString("world");
    EXPECT_TRUE(dict->sanityCheck());
    EXPECT_EQ(dict->getStringLength(0), 5u);
    EXPECT_EQ(dict->getString(1), std::string_view("world"));

    // Corrupt offset[1] to be smaller than offset[0] (non-monotonic -> would underflow).
    dict->getOffsetChunk()->setValue<DictionaryChunk::string_offset_t>(7, 0);
    dict->getOffsetChunk()->setValue<DictionaryChunk::string_offset_t>(3, 1);
    EXPECT_FALSE(dict->sanityCheck());
    EXPECT_THROW((void)dict->getStringLength(0), StorageException);
    EXPECT_THROW((void)dict->getString(0), StorageException);

    // Out-of-bounds index must throw StorageException.
    EXPECT_THROW((void)dict->getStringLength(2), StorageException);
    EXPECT_THROW((void)dict->getString(2), StorageException);
}

// Backport regression for LadybugDB/ladybug c20f0dd66e:
// DiskArrayCollection::addDiskArray() used `numHeaders % NUM_HEADERS_PER_PAGE` instead of
// `oldSize / NUM_HEADERS_PER_PAGE`, placing array 0 on page 1 instead of page 0.
TEST_F(UpstreamStorageBackportsTest, DiskArrayCollectionPlacesHeadersOnSequentialPages) {
    auto* sm = database->getStorageManager();
    auto* dataFH = sm->getDataFH();
    auto& shadowFile = sm->getShadowFile();
    auto* pageManager = dataFH->getPageManager();

    DiskArrayCollection collection{*dataFH, shadowFile};
    const auto id0 = collection.addDiskArray();
    const auto id1 = collection.addDiskArray();
    ASSERT_EQ(id0, 0u);
    ASSERT_EQ(id1, 1u);

    auto arr0 = collection.getDiskArray<uint64_t>(0);
    auto arr1 = collection.getDiskArray<uint64_t>(1);
    EXPECT_EQ(arr0->getNumElements(), 0u);
    EXPECT_EQ(arr1->getNumElements(), 0u);

    const auto firstHeaderPage = pageManager->allocatePage();
    const auto pagesBeforeCheckpoint = dataFH->getNumPages();
    collection.checkpoint(firstHeaderPage, *pageManager);
    collection.checkpointInMemory();
    // Two disk arrays easily fit on a single HeaderPage; checkpoint must not allocate extra
    // header pages because of the old `numHeaders % NUM_HEADERS_PER_PAGE` bug.
    EXPECT_EQ(dataFH->getNumPages(), pagesBeforeCheckpoint);
    shadowFile.flushAll(*conn->getClientContext());
    shadowFile.applyShadowPages(*conn->getClientContext());

    // Reopen collection from disk: page 0 must contain both headers.
    DiskArrayCollection reopened{*dataFH, shadowFile, firstHeaderPage};
    EXPECT_NO_THROW((void)reopened.getDiskArray<uint64_t>(0));
    EXPECT_NO_THROW((void)reopened.getDiskArray<uint64_t>(1));
}

// Backport regression for LadybugDB/ladybug 7e4248202e + eff87c1e1a:
// 1. PageState::spinLock passed oldStateAndVersion by value to tryLock, causing an infinite loop
//    if the state/version changed once.
// 2. PageState::resetToEvicted() zeroed the version instead of incrementing it (ABA risk).
TEST_F(UpstreamStorageBackportsTest, PageStateResetIncrementsVersionAndSpinLockUnblocks) {
    PageState state;
    const auto initial = state.getStateAndVersion();
    ASSERT_TRUE(state.tryLock(initial));
    state.unlock();
    const auto unlocked = state.getStateAndVersion();
    ASSERT_TRUE(state.tryLock(unlocked));
    const auto versionBeforeEvict = PageState::getVersion(state.getStateAndVersion());
    state.resetToEvicted();
    const auto afterEvict = state.getStateAndVersion();
    EXPECT_EQ(PageState::getState(afterEvict), PageState::EVICTED);
    EXPECT_EQ(PageState::getVersion(afterEvict), versionBeforeEvict + 1);

#if !defined(_WIN32)
    // Run spinLock under a 2-second alarm in a forked child so the unfixed livelock fails fast
    // instead of hanging the test runner.
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        alarm(2);
        PageState s;
        const auto stale = s.getStateAndVersion();
        // Bump version so `stale` no longer matches current stateAndVersion.
        if (!s.tryLock(stale)) {
            _exit(2);
        }
        s.unlock();
        // With the bug, spinLock(stale) passes `stale` by value to tryLock and loops forever.
        // With the fix, compare_exchange_strong updates local oldStateAndVersion and acquires lock.
        s.spinLock(stale);
        s.unlock();
        _exit(0);
    }
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0)
        << "PageState::spinLock livelocked or crashed (status=" << status << ")";
#endif
}

// Backport regression for LadybugDB/ladybug a0063158d2:
// MERGE with multiple ON MATCH SET clauses on the same rel dropped the second mapping in
// executorInfo, causing the second SET executor to read a garbage rel ID.
TEST_F(UpstreamStorageBackportsTest, MergeMultipleOnMatchSetSameRel) {
    execOk("CREATE NODE TABLE N(id INT64 PRIMARY KEY);");
    execOk("CREATE REL TABLE R(FROM N TO N, a INT64, b INT64);");
    execOk("CREATE (:N {id: 1}), (:N {id: 2});");
    execOk("UNWIND [1, 1] AS x "
           "MATCH (u:N {id: 1}), (v:N {id: 2}) "
           "MERGE (u)-[r:R]->(v) "
           "ON CREATE SET r.a = 10, r.b = 20 "
           "ON MATCH SET r.a = 30, r.b = 40;");
    EXPECT_EQ(queryRows("MATCH (:N {id: 1})-[r:R]->(:N {id: 2}) RETURN r.a, r.b;"),
        (std::vector<std::string>{"30|40\n"}));
}

// Backport regression for LadybugDB/ladybug#1778 (6c72252224):
// Deleting a target node of a forward-only rel table while the transaction holds an uncommitted
// rel segfaulted instead of throwing the direction error.
TEST_F(UpstreamStorageBackportsTest, DeleteNodeWithUncommittedForwardOnlyRelThrowsInsteadOfCrash) {
    execOk("CREATE NODE TABLE N(id INT64 PRIMARY KEY);");
    execOk("CREATE REL TABLE FwdRel(FROM N TO N) WITH (storage_direction = 'fwd');");
    execOk("CREATE (:N {id: 1}), (:N {id: 2});");
    execOk("BEGIN TRANSACTION;");
    execOk("MATCH (a:N {id: 1}), (b:N {id: 2}) CREATE (a)-[:FwdRel]->(b);");
    auto res = conn->query("MATCH (b:N {id: 2}) DELETE b;");
    EXPECT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("bwd"), std::string::npos)
        << "Unexpected error: " << res->getErrorMessage();
}

// Backport regression for LadybugDB/ladybug#1053 (bcf3fb4f16):
// NodeGroup::delete_ must hold chunkedGroups lock while deleting so concurrent scans cannot see
// deletionStatus before deletionVersions are allocated.
TEST_F(UpstreamStorageBackportsTest, NodeGroupDeleteConcurrentWithScan) {
    execOk("CREATE NODE TABLE Person(id INT64 PRIMARY KEY);");
    execOk("UNWIND range(1, 2048) AS i CREATE (:Person {id: i});");
    execOk("CHECKPOINT;");

    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::mutex failureMtx;
    std::string failure;
    auto recordFailure = [&](std::string msg) {
        std::lock_guard<std::mutex> guard(failureMtx);
        if (failure.empty()) {
            failure = std::move(msg);
        }
        failed.store(true);
    };

    std::thread reader([&] {
        main::Connection scanConn(database.get());
        while (!stop.load()) {
            auto res = scanConn.query("MATCH (p:Person) RETURN count(*);");
            if (!res->isSuccess()) {
                recordFailure(res->getErrorMessage());
                return;
            }
            const auto count = res->getNext()->getValue(0)->getValue<int64_t>();
            if (count != 2048) {
                recordFailure("Expected count 2048, got " + std::to_string(count));
                return;
            }
        }
    });

    for (int round = 0; round < 30 && !failed.load(); ++round) {
        execOk("BEGIN TRANSACTION;");
        execOk("MATCH (p:Person) WHERE p.id <= 64 DELETE p;");
        execOk("ROLLBACK;");
    }
    stop.store(true);
    reader.join();
    EXPECT_FALSE(failed.load()) << failure;
}

// Review follow-up for P1 #1:
// PageState::spinLock must not treat a refreshed LOCKED state as acquirable (LOCKED -> LOCKED).
TEST_F(UpstreamStorageBackportsTest, PageStateSpinLockWaitsWhileLocked) {
    PageState state;
    // Transition EVICTED -> LOCKED -> UNLOCKED.
    ASSERT_TRUE(state.tryLock(state.getStateAndVersion()));
    state.unlock();

    const auto unlockedSnapshot = state.getStateAndVersion();
    ASSERT_EQ(PageState::getState(unlockedSnapshot), PageState::UNLOCKED);
    // Thread A acquires LOCKED using the snapshot.
    ASSERT_TRUE(state.tryLock(unlockedSnapshot));

    std::atomic<bool> contenderStarted{false};
    std::atomic<bool> contenderAcquired{false};
    std::thread contender([&] {
        contenderStarted.store(true, std::memory_order_release);
        state.spinLock(unlockedSnapshot);
        contenderAcquired.store(true, std::memory_order_release);
        state.unlock();
    });

    while (!contenderStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const bool acquiredWhileLocked = contenderAcquired.load(std::memory_order_acquire);

    // Release Thread A's lock so contender can finish cleanly even when asserting failure.
    state.unlock();
    contender.join();

    EXPECT_FALSE(acquiredWhileLocked) << "spinLock returned while Thread A still held LOCKED";
    EXPECT_TRUE(contenderAcquired.load(std::memory_order_acquire));
}

// Review follow-up for P1 #1:
// BufferManager::removePageFromFrame must wait on LOCKED, retry only from UNLOCKED/MARKED, and
// return without releasing or decrementing usedMemory if a concurrent evictor already published
// EVICTED.
TEST_F(UpstreamStorageBackportsTest, RemovePageFromFrameContentionWaitsOnLockedAndSkipsEvicted) {
    auto* sm = database->getStorageManager();
    auto* fh = sm->getDataFH();
    auto* bm = database->getMemoryManager()->getBufferManager();
    auto* pm = fh->getPageManager();

    std::array<uint8_t, LBUG_PAGE_SIZE> zeros{};

    // Outcome 1: page is LOCKED by a pin holder -> remover waits until unpin, then evicts once.
    {
        const auto pageIdx = pm->allocatePage();
        fh->writePageToFile(zeros.data(), pageIdx);
        (void)fh->pinPage(pageIdx, PageReadPolicy::READ_PAGE);
        const auto usedWhilePinned = bm->getUsedMemory();

        std::atomic<bool> started{false};
        std::atomic<bool> finished{false};
        std::thread remover([&] {
            started.store(true, std::memory_order_release);
            fh->removePageFromFrameIfNecessary(pageIdx);
            finished.store(true, std::memory_order_release);
        });

        while (!started.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const bool finishedWhilePinned = finished.load(std::memory_order_acquire);

        fh->unpinPage(pageIdx);
        remover.join();

        EXPECT_FALSE(finishedWhilePinned)
            << "removePageFromFrame returned while page was still pinned (LOCKED)";
        EXPECT_EQ(fh->getPageState(pageIdx)->getState(), PageState::EVICTED);
        EXPECT_EQ(bm->getUsedMemory(), usedWhilePinned - LBUG_PAGE_SIZE);
    }

    // Outcome 2: page is LOCKED by a concurrent evictor that transitions it to EVICTED ->
    // remover must wait on LOCKED and then return without decrementing usedMemory again.
    {
        const auto pageIdx = pm->allocatePage();
        fh->writePageToFile(zeros.data(), pageIdx);
        (void)fh->pinPage(pageIdx, PageReadPolicy::READ_PAGE);
        const auto usedWhileLocked = bm->getUsedMemory();

        std::atomic<bool> started{false};
        std::atomic<bool> finished{false};
        std::thread remover([&] {
            started.store(true, std::memory_order_release);
            fh->removePageFromFrameIfNecessary(pageIdx);
            finished.store(true, std::memory_order_release);
        });

        while (!started.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const bool finishedWhileLocked = finished.load(std::memory_order_acquire);

        // Simulate concurrent evictor publishing EVICTED without changing usedMemory here so any
        // erroneous freeUsedMemory() call by the remover is immediately observable.
        fh->getPageState(pageIdx)->resetToEvicted();
        remover.join();

        EXPECT_FALSE(finishedWhileLocked)
            << "removePageFromFrame did not wait for concurrent evictor holding LOCKED";
        EXPECT_EQ(fh->getPageState(pageIdx)->getState(), PageState::EVICTED);
        EXPECT_EQ(bm->getUsedMemory(), usedWhileLocked)
            << "removePageFromFrame double-charged usedMemory on an already-EVICTED page";
    }
}

// Review follow-up for P1 #2:
// Exercise stale EVICTED eviction-queue cleanup concurrently with re-pinning the same pages
// (covers both default mmap mode and BM_MALLOC mode).
TEST_F(UpstreamStorageBackportsTest, BufferManagerStaleEvictionQueueCleanupWithConcurrentRepin) {
    // Use a 64-page buffer pool (evictionQueue capacity = 128) so pinning 80 pressure pages
    // deterministically drives evictPages() through stale EVICTED queue entries concurrently with
    // re-pinning those same target pages.
    conn.reset();
    database.reset();
    main::SystemConfig smallPoolConfig{256 * 1024 /*bufferPoolSize = 64 pages*/,
        2 /*maxNumThreads*/};
    smallPoolConfig.autoCheckpoint = false;
    smallPoolConfig.forceCheckpointOnClose = false;
    database = std::make_unique<main::Database>(databasePath, smallPoolConfig);
    conn = std::make_unique<main::Connection>(database.get());

    auto* sm = database->getStorageManager();
    auto* fh = sm->getDataFH();
    auto* pm = fh->getPageManager();

    constexpr size_t kTargetPages = 8;
    constexpr size_t kPressurePages = 80;
    std::vector<page_idx_t> targetPages;
    std::vector<page_idx_t> pressurePages;
    targetPages.reserve(kTargetPages);
    pressurePages.reserve(kPressurePages);

    std::array<uint8_t, LBUG_PAGE_SIZE> buf{};
    for (size_t i = 0; i < kTargetPages; ++i) {
        const auto p = pm->allocatePage();
        buf.fill(static_cast<uint8_t>(0xA0 + i));
        fh->writePageToFile(buf.data(), p);
        targetPages.push_back(p);
    }
    for (size_t i = 0; i < kPressurePages; ++i) {
        const auto p = pm->allocatePage();
        buf.fill(static_cast<uint8_t>(0x10 + (i % 16)));
        fh->writePageToFile(buf.data(), p);
        pressurePages.push_back(p);
    }

    for (int epoch = 0; epoch < 12; ++epoch) {
        // Seed stale EVICTED entries in evictionQueue: pin+unpin inserts queue slots, then
        // removePageFromFrameIfNecessary transitions pages to EVICTED leaving those slots stale.
        for (auto p : targetPages) {
            (void)fh->pinPage(p, PageReadPolicy::READ_PAGE);
            fh->unpinPage(p);
            fh->removePageFromFrameIfNecessary(p);
        }

        std::atomic<bool> stop{false};
        std::atomic<bool> failed{false};
        std::mutex failureMtx;
        std::string failure;
        auto recordFailure = [&](std::string msg) {
            std::lock_guard<std::mutex> guard(failureMtx);
            if (failure.empty()) {
                failure = std::move(msg);
            }
            failed.store(true, std::memory_order_release);
        };

        // Thread A pins all 80 pressure pages (> 64-page pool), forcing evictPages() to sweep the
        // stale EVICTED entries via evictionCandidate.isEvicted() -> tryLock -> tryClear ->
        // resetToEvicted().
        std::thread evictor([&] {
            try {
                for (int pass = 0; pass < 2 && !failed.load(std::memory_order_acquire); ++pass) {
                    for (auto p : pressurePages) {
                        auto* frame = fh->pinPage(p, PageReadPolicy::READ_PAGE);
                        if (frame == nullptr) {
                            recordFailure("pressure pin returned null frame");
                            return;
                        }
                        fh->unpinPage(p);
                    }
                }
            } catch (const std::exception& e) {
                recordFailure(std::string("pressure pin threw: ") + e.what());
            }
            stop.store(true, std::memory_order_release);
        });

        // Thread B concurrently re-pins the stale-queued target pages and verifies non-null frames
        // and intact sentinel bytes.
        try {
            while (!stop.load(std::memory_order_acquire) &&
                   !failed.load(std::memory_order_acquire)) {
                for (size_t i = 0; i < kTargetPages; ++i) {
                    const auto p = targetPages[i];
                    const auto expectedByte = static_cast<uint8_t>(0xA0 + i);
                    auto* frame = fh->pinPage(p, PageReadPolicy::READ_PAGE);
                    if (frame == nullptr) {
                        recordFailure("target pin returned null frame");
                        break;
                    }
                    if (frame[0] != expectedByte || frame[LBUG_PAGE_SIZE - 1] != expectedByte) {
                        fh->unpinPage(p);
                        recordFailure("re-pinned frame had unexpected sentinel byte");
                        break;
                    }
                    fh->unpinPage(p);
                }
            }
        } catch (const std::exception& e) {
            recordFailure(std::string("target thread threw: ") + e.what());
        }

        evictor.join();
        ASSERT_FALSE(failed.load(std::memory_order_acquire))
            << "epoch " << epoch << ": " << failure;
    }
}

// Review follow-up for BM_MALLOC optimisticRead reader lifetime:
// 1. A throwing optimisticRead callback must unwind readerCount via RAII so a subsequent
//    removePageFromFrameIfNecessary() never blocks waiting on a leaked reader count.
// 2. Concurrent optimisticReadPage() (including occasional throws) racing with
//    removePageFromFrameIfNecessary() must never dereference a freed buffer or deadlock.
TEST_F(UpstreamStorageBackportsTest, OptimisticReadThrowingCallbackDoesNotBlockRemoval) {
    auto* sm = database->getStorageManager();
    auto* fh = sm->getDataFH();
    auto* pm = fh->getPageManager();

    const auto pageIdx = pm->allocatePage();
    std::array<uint8_t, LBUG_PAGE_SIZE> buf{};
    buf.fill(0x5C);
    fh->writePageToFile(buf.data(), pageIdx);

    // Load page into memory as UNLOCKED.
    (void)fh->pinPage(pageIdx, PageReadPolicy::READ_PAGE);
    fh->unpinPage(pageIdx);
    ASSERT_EQ(fh->getPageState(pageIdx)->getState(), PageState::UNLOCKED);

    EXPECT_THROW(
        fh->optimisticReadPage(pageIdx,
            [](uint8_t*) { throw RuntimeException("synthetic optimistic read failure"); }),
        RuntimeException);
#if BM_MALLOC
    ASSERT_EQ(fh->getPageState(pageIdx)->getReaderCount(), 0u)
        << "throwing optimisticRead callback leaked readerCount";
#endif

    // Removal must complete without hanging and leave the page EVICTED.
    fh->removePageFromFrameIfNecessary(pageIdx);
    EXPECT_EQ(fh->getPageState(pageIdx)->getState(), PageState::EVICTED);

    // Concurrent optimisticReadPage (normal + throwing) racing with removePageFromFrameIfNecessary.
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::mutex failureMtx;
    std::string failure;
    auto recordFailure = [&](std::string msg) {
        std::lock_guard<std::mutex> guard(failureMtx);
        if (failure.empty()) {
            failure = std::move(msg);
        }
        failed.store(true, std::memory_order_release);
    };

    std::thread remover([&] {
        for (int i = 0; i < 400 && !failed.load(std::memory_order_acquire); ++i) {
            fh->removePageFromFrameIfNecessary(pageIdx);
            std::this_thread::yield();
        }
        stop.store(true, std::memory_order_release);
    });

    int iter = 0;
    while (!stop.load(std::memory_order_acquire) && !failed.load(std::memory_order_acquire)) {
        ++iter;
        if ((iter % 17) == 0) {
            try {
                fh->optimisticReadPage(pageIdx,
                    [](uint8_t*) { throw RuntimeException("periodic throw"); });
                recordFailure("expected periodic throw from optimisticReadPage");
            } catch (const RuntimeException&) {
                // Expected.
            }
        } else {
            uint8_t first = 0;
            uint8_t last = 0;
            fh->optimisticReadPage(pageIdx, [&](uint8_t* frame) {
                first = frame[0];
                last = frame[LBUG_PAGE_SIZE - 1];
            });
            if (first != 0x5C || last != 0x5C) {
                recordFailure("optimisticReadPage observed corrupted sentinel bytes");
            }
        }
    }

    remover.join();
#if BM_MALLOC
    EXPECT_EQ(fh->getPageState(pageIdx)->getReaderCount(), 0u);
#endif
    EXPECT_FALSE(failed.load(std::memory_order_acquire)) << failure;
}

// Follow-up P1 regression for PageState::resetToEvicted():
// Evicting a dirty page without flushing (e.g. removePageFromFrame(..., shouldFlush=false)) must
// clear DIRTY_MASK; otherwise flushAllDirtyPagesInFrames() writes the released frame (zeroes on
// mmap, decommitted/null on Windows/BM_MALLOC) over valid disk data.
TEST_F(UpstreamStorageBackportsTest, EvictedDirtyPageNotFlushedOverDiskData) {
    auto* sm = database->getStorageManager();
    auto* fh = sm->getDataFH();
    auto* pm = fh->getPageManager();

    const auto pageIdx = pm->allocatePage();
    std::array<uint8_t, LBUG_PAGE_SIZE> onDisk{};
    onDisk.fill(0xAB);
    fh->writePageToFile(onDisk.data(), pageIdx);

    auto* frame = fh->pinPage(pageIdx, PageReadPolicy::READ_PAGE);
    ASSERT_NE(frame, nullptr);
    const auto versionBeforeDirty =
        PageState::getVersion(fh->getPageState(pageIdx)->getStateAndVersion());
    std::memset(frame, 0xCD, LBUG_PAGE_SIZE);
    fh->setLockedPageDirty(pageIdx);
    ASSERT_TRUE(fh->getPageState(pageIdx)->isDirty());
    fh->unpinPage(pageIdx);

    // Evict without flushing (mirrors ShadowFile::clear / FreeSpaceManager::evictPages).
    fh->removePageFromFrameIfNecessary(pageIdx);
    const auto afterEvict = fh->getPageState(pageIdx)->getStateAndVersion();
    EXPECT_EQ(PageState::getState(afterEvict), PageState::EVICTED);
    EXPECT_FALSE(fh->getPageState(pageIdx)->isDirty());
    EXPECT_EQ(PageState::getVersion(afterEvict), versionBeforeDirty + 2);

    // A subsequent flushAllDirtyPagesInFrames() must not overwrite the on-disk page.
    fh->flushAllDirtyPagesInFrames();

    std::array<uint8_t, LBUG_PAGE_SIZE> readBack{};
    fh->readPageFromDisk(readBack.data(), pageIdx);
    EXPECT_EQ(readBack, onDisk);

    // Packed-state rollover boundary: incrementing the max 55-bit version must not carry into
    // bit 55 (DIRTY_MASK).
    constexpr uint64_t kMaxCleanVersion = (uint64_t{1} << 55) - 1;
    constexpr uint64_t kDirtyBit = uint64_t{1} << 55;
    const auto rolled =
        PageState::nextEvictedStateAndVersion((PageState::LOCKED << 56) | kMaxCleanVersion);
    EXPECT_EQ(PageState::getState(rolled), PageState::EVICTED);
    EXPECT_EQ(rolled & kDirtyBit, 0u);
    EXPECT_EQ(PageState::getVersion(rolled), 0u);
}

// Follow-up P2 regression for DictionaryColumn::scan / materializeToStringChunkDictionary:
// Corrupt dictionary indices (including {0, UINT32_MAX} which wraps uint32_t span arithmetic to 0,
// first out-of-bounds index, and large out-of-range indices) must throw StorageException BEFORE
// requesting any offset-buffer allocation, while the last valid index succeeds as a control.
TEST_F(UpstreamStorageBackportsTest, DictionaryColumnRejectsOutOfRangeAndWraparoundIndices) {
    struct ScopedAllocationObserver {
        static std::vector<uint64_t>& requests() {
            static std::vector<uint64_t> log;
            return log;
        }
        static void onAllocate(uint64_t requestedElements) {
            requests().push_back(requestedElements);
            if (requestedElements > 1024) {
                throw std::runtime_error("unexpected oversized dictionary offset allocation");
            }
        }
        ScopedAllocationObserver() {
            requests().clear();
            DictionaryColumn::setOffsetBufferAllocationObserverForTest(&onAllocate);
        }
        ~ScopedAllocationObserver() {
            DictionaryColumn::setOffsetBufferAllocationObserverForTest(nullptr);
            requests().clear();
        }
    };

    auto* mm = database->getMemoryManager();
    auto* sm = database->getStorageManager();
    PageManager pageManager{sm->getDataFH()};
    StringColumn col{"corrupt_dict", LogicalType::STRING(), sm->getDataFH(), mm,
        &sm->getShadowFile(), false /*enableCompression*/};

    auto buildChunkWithIndexAtRow1 = [&](DictionaryChunk::string_index_t row1Index) {
        auto chunk = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::STRING(),
            false /*enableCompression*/, 4 /*capacity*/, ResidencyState::IN_MEMORY,
            true /*hasNullData*/);
        auto chunkState = std::make_shared<DataChunkState>();
        ValueVector vec{LogicalType::STRING(), mm, chunkState};
        chunkState->getSelVectorUnsafe().setSelSize(3);
        StringVector::addString(&vec, 0, "alpha");
        StringVector::addString(&vec, 1, "beta");
        StringVector::addString(&vec, 2, "gamma");
        chunk->append(&vec, chunkState->getSelVector());
        auto& strChunk = chunk->cast<StringChunkData>();
        strChunk.getIndexColumnChunk()->setValue<DictionaryChunk::string_index_t>(row1Index, 1);
        chunk->flush(pageManager);
        return chunk;
    };

    ScopedAllocationObserver observer;

    // Control: row 1 points to the last valid dictionary index (2 = "gamma"). Both paths must
    // allocate exactly (last - first + 2) = 4 elements and return {"alpha", "gamma"}.
    {
        auto validChunk = buildChunkWithIndexAtRow1(2u);
        ChunkState state;
        state.column = &col;
        state.segmentStates.resize(1);
        validChunk->initializeScanState(state.segmentStates[0], &col);

        auto vecState = std::make_shared<DataChunkState>();
        ValueVector outVec{LogicalType::STRING(), mm, vecState};
        vecState->getSelVectorUnsafe().setSelSize(2);
        ScopedAllocationObserver::requests().clear();
        col.scan(state, 0 /*startRow*/, 2 /*numRows*/, &outVec, 0 /*offset*/);
        EXPECT_EQ(outVec.getValue<ku_string_t>(0).getAsString(), "alpha");
        EXPECT_EQ(outVec.getValue<ku_string_t>(1).getAsString(), "gamma");
        EXPECT_EQ(ScopedAllocationObserver::requests(), (std::vector<uint64_t>{4}));

        auto outChunk = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::STRING(),
            false /*enableCompression*/, 4 /*capacity*/, ResidencyState::IN_MEMORY,
            true /*hasNullData*/);
        ScopedAllocationObserver::requests().clear();
        col.scan(state, outChunk.get(), 0 /*offsetInChunk*/, 2 /*numValues*/);
        auto& outStrChunk = outChunk->cast<StringChunkData>();
        EXPECT_EQ(outStrChunk.getValue<std::string>(0), "alpha");
        EXPECT_EQ(outStrChunk.getValue<std::string>(1), "gamma");
        EXPECT_EQ(ScopedAllocationObserver::requests(), (std::vector<uint64_t>{4}));
    }

    const std::array<DictionaryChunk::string_index_t, 3> badIndices = {
        3u,
        1000000000u,
        std::numeric_limits<DictionaryChunk::string_index_t>::max(),
    };

    for (const auto badIndex : badIndices) {
        auto chunk = buildChunkWithIndexAtRow1(badIndex);
        ChunkState state;
        state.column = &col;
        state.segmentStates.resize(1);
        chunk->initializeScanState(state.segmentStates[0], &col);

        // Path 1: ValueVector scan -> DictionaryColumn::scan().
        auto vecState = std::make_shared<DataChunkState>();
        ValueVector outVec{LogicalType::STRING(), mm, vecState};
        vecState->getSelVectorUnsafe().setSelSize(2);
        ScopedAllocationObserver::requests().clear();
        EXPECT_THROW(col.scan(state, 0 /*startRow*/, 2 /*numRows*/, &outVec, 0 /*offset*/),
            StorageException)
            << "DictionaryColumn::scan did not reject corrupt index " << badIndex;
        EXPECT_TRUE(ScopedAllocationObserver::requests().empty())
            << "DictionaryColumn::scan attempted allocation before validating index " << badIndex;

        // Path 2: Partial chunk scan -> DictionaryColumn::materializeToStringChunkDictionary().
        auto outChunk = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::STRING(),
            false /*enableCompression*/, 4 /*capacity*/, ResidencyState::IN_MEMORY,
            true /*hasNullData*/);
        ScopedAllocationObserver::requests().clear();
        EXPECT_THROW(col.scan(state, outChunk.get(), 0 /*offsetInChunk*/, 2 /*numValues*/),
            StorageException)
            << "materializeToStringChunkDictionary did not reject corrupt index " << badIndex;
        EXPECT_TRUE(ScopedAllocationObserver::requests().empty())
            << "materializeToStringChunkDictionary attempted allocation before validating index "
            << badIndex;
    }
}

// Backport regression for LadybugDB/ladybug 3ff275a1a3:
// ChunkedNodeGroup::rollbackInsert must truncate column chunks (not just reset numRows) so
// subsequent inserts after a failed or rolled-back COPY do not observe mismatched chunk lengths.
TEST_F(UpstreamStorageBackportsTest, CopyNodeRollbackWithExistingRowsPreservesColumnLengths) {
    execOk("CREATE NODE TABLE P(id INT64, v INT64, PRIMARY KEY (id));");
    execOk("CREATE (:P {id: 0, v: 0});");
    execOk("CREATE (:P {id: 1, v: 1});");

    auto dupRes = conn->query("COPY P FROM (UNWIND [100, 101, 0] AS i RETURN i, i * 10);");
    EXPECT_FALSE(dupRes->isSuccess());
    EXPECT_EQ(queryRows("MATCH (p:P) RETURN p.id, p.v ORDER BY p.id;"),
        (std::vector<std::string>{"0|0\n", "1|1\n"}));

    execOk("CREATE (:P {id: 7, v: 70});");
    EXPECT_EQ(queryRows("MATCH (p:P) RETURN p.id, p.v ORDER BY p.id;"),
        (std::vector<std::string>{"0|0\n", "1|1\n", "7|70\n"}));
    EXPECT_EQ(queryRows("MATCH (p:P {id: 7}) RETURN p.id, p.v;"),
        (std::vector<std::string>{"7|70\n"}));
    execOk("CHECKPOINT;");
    reopen();
    EXPECT_EQ(queryRows("MATCH (p:P) RETURN p.id, p.v ORDER BY p.id;"),
        (std::vector<std::string>{"0|0\n", "1|1\n", "7|70\n"}));

    execOk("CREATE NODE TABLE Q(id INT64, name STRING, PRIMARY KEY (id));");
    execOk("CREATE (:Q {id: 1, name: 'alice'});");
    execOk("CREATE (:Q {id: 2, name: 'bob'});");
    execOk("BEGIN TRANSACTION;");
    execOk("COPY Q FROM (UNWIND [10, 11] AS i RETURN i, 'temp');");
    execOk("ROLLBACK;");
    EXPECT_EQ(queryRows("MATCH (q:Q) RETURN q.id, q.name ORDER BY q.id;"),
        (std::vector<std::string>{"1|alice\n", "2|bob\n"}));
    execOk("CREATE (:Q {id: 3, name: 'charlie'});");
    EXPECT_EQ(queryRows("MATCH (q:Q {id: 3}) RETURN q.id, q.name;"),
        (std::vector<std::string>{"3|charlie\n"}));
    execOk("CHECKPOINT;");
    reopen();
    EXPECT_EQ(queryRows("MATCH (q:Q) RETURN q.id, q.name ORDER BY q.id;"),
        (std::vector<std::string>{"1|alice\n", "2|bob\n", "3|charlie\n"}));
}

struct FaultInjectingFileInfo final : FileInfo {
    FaultInjectingFileInfo(std::string path, FileSystem* fs, std::unique_ptr<FileInfo> inner)
        : FileInfo{std::move(path), fs}, inner{std::move(inner)} {}

    std::unique_ptr<FileInfo> inner;
};

class FaultInjectingFileSystem final : public FileSystem {
public:
    FaultInjectingFileSystem(std::string targetPath, std::string homeDir)
        : FileSystem{homeDir}, targetPath{std::move(targetPath)}, localFS{std::move(homeDir)} {}

    bool canHandleFile(const std::string_view path) const override { return path == targetPath; }

    std::unique_ptr<FileInfo> openFile(const std::string& path, FileOpenFlags flags,
        main::ClientContext* context = nullptr) override {
        return std::make_unique<FaultInjectingFileInfo>(path, this,
            localFS.openFile(path, flags, context));
    }

    void syncFile(const FileInfo& fileInfo) const override {
        fileInfo.constCast<FaultInjectingFileInfo>().inner->syncFile();
    }

    mutable std::atomic<bool> failNextRead{false};
    mutable std::atomic<bool> failNextWrite{false};

protected:
    void readFromFile(FileInfo& fileInfo, void* buffer, uint64_t numBytes,
        uint64_t position) const override {
        if (failNextRead.exchange(false, std::memory_order_acq_rel)) {
            throw IOException("injected read I/O failure");
        }
        fileInfo.cast<FaultInjectingFileInfo>().inner->readFromFile(buffer, numBytes, position);
    }

    int64_t readFile(FileInfo& fileInfo, void* buf, size_t nbyte) const override {
        return fileInfo.cast<FaultInjectingFileInfo>().inner->readFile(buf, nbyte);
    }

    void writeFile(FileInfo& fileInfo, const uint8_t* buffer, uint64_t numBytes,
        uint64_t offset) const override {
        if (failNextWrite.exchange(false, std::memory_order_acq_rel)) {
            throw IOException("injected write I/O failure");
        }
        fileInfo.cast<FaultInjectingFileInfo>().inner->writeFile(buffer, numBytes, offset);
    }

    int64_t seek(FileInfo& fileInfo, uint64_t offset, int whence) const override {
        return fileInfo.cast<FaultInjectingFileInfo>().inner->seek(offset, whence);
    }

    void truncate(FileInfo& fileInfo, uint64_t size) const override {
        fileInfo.cast<FaultInjectingFileInfo>().inner->truncate(size);
    }

    uint64_t getFileSize(const FileInfo& fileInfo) const override {
        return fileInfo.constCast<FaultInjectingFileInfo>().inner->getFileSize();
    }

private:
    std::string targetPath;
    LocalFileSystem localFS;
};

// Regression for BufferManager read I/O exception unwinding:
// A thrown read error in claimAFrame()/cachePageIntoFrame() must unwind the LOCKED PageState,
// frame ownership, and usedMemory reservation so retries and removal complete cleanly.
TEST_F(UpstreamStorageBackportsTest, BufferManagerReadIOErrorUnwindsLockAndAccounting) {
    const auto filePath = (testDirectory / "bm_read_io_error.db").string();
    VirtualFileSystem vfs{testDirectory.string()};
    auto faultFS = std::make_unique<FaultInjectingFileSystem>(filePath, testDirectory.string());
    auto* faultFSPtr = faultFS.get();
    vfs.registerFileSystem(std::move(faultFS));

    constexpr uint64_t kMaxDBSize = 2 * LBUG_PAGE_SIZE * StorageConstants::PAGE_GROUP_SIZE;
    BufferManager bm{testDirectory.string(), "", 2 * LBUG_PAGE_SIZE, kMaxDBSize, &vfs,
        false /*readOnly*/};
    auto* fh =
        bm.getFileHandle(filePath, FileHandle::O_PERSISTENT_FILE_CREATE_NOT_EXISTS, &vfs, nullptr);

    const auto pageIdx = fh->addNewPage();
    std::array<uint8_t, LBUG_PAGE_SIZE> onDisk{};
    onDisk.fill(0x5A);
    fh->writePageToFile(onDisk.data(), pageIdx);

    const auto baseUsedMemory = bm.getUsedMemory();
    ASSERT_EQ(fh->getPageState(pageIdx)->getState(), PageState::EVICTED);

    faultFSPtr->failNextRead.store(true, std::memory_order_release);
    EXPECT_THROW(
        fh->optimisticReadPage(pageIdx, [](uint8_t*) { FAIL() << "callback should not run"; }),
        IOException);

    // Check state and memory accounting BEFORE retrying.
    ASSERT_EQ(fh->getPageState(pageIdx)->getState(), PageState::EVICTED);
    EXPECT_FALSE(fh->getPageState(pageIdx)->isDirty());
    EXPECT_EQ(bm.getUsedMemory(), baseUsedMemory);
#if BM_MALLOC
    EXPECT_EQ(fh->getPageState(pageIdx)->getPage(), nullptr);
    EXPECT_EQ(fh->getPageState(pageIdx)->getReaderCount(), 0u);
#endif

    // Removal on an unwound evicted page must return immediately (never spin on LOCKED).
    fh->removePageFromFrameIfNecessary(pageIdx);
    EXPECT_EQ(bm.getUsedMemory(), baseUsedMemory);

    // Subsequent read succeeds once I/O recovers.
    std::array<uint8_t, LBUG_PAGE_SIZE> observed{};
    fh->optimisticReadPage(pageIdx,
        [&](uint8_t* frame) { std::memcpy(observed.data(), frame, observed.size()); });
    EXPECT_EQ(observed, onDisk);
    EXPECT_EQ(bm.getUsedMemory(), baseUsedMemory + LBUG_PAGE_SIZE);

    fh->removePageFromFrameIfNecessary(pageIdx);
    EXPECT_EQ(fh->getPageState(pageIdx)->getState(), PageState::EVICTED);
    EXPECT_EQ(bm.getUsedMemory(), baseUsedMemory);

    // Also verify the pool-full / OOM path (claimAFrame() returning false) resets the target page
    // to EVICTED exactly once inside pin()'s catch block without disturbing a concurrently held
    // pinned page or leaking usedMemory.
    const auto page1 = fh->addNewPage();
    std::array<uint8_t, LBUG_PAGE_SIZE> onDisk1{};
    onDisk1.fill(0x6B);
    fh->writePageToFile(onDisk1.data(), page1);

    ASSERT_NE(fh->pinPage(pageIdx, PageReadPolicy::READ_PAGE), nullptr);
    ASSERT_EQ(bm.getUsedMemory(), baseUsedMemory + LBUG_PAGE_SIZE);
    const auto versionBeforeOom =
        PageState::getVersion(fh->getPageState(page1)->getStateAndVersion());
    EXPECT_THROW(fh->pinPage(page1, PageReadPolicy::READ_PAGE), BufferManagerException);
    ASSERT_EQ(fh->getPageState(page1)->getState(), PageState::EVICTED);
    EXPECT_EQ(PageState::getVersion(fh->getPageState(page1)->getStateAndVersion()),
        versionBeforeOom + 1);
    EXPECT_EQ(bm.getUsedMemory(), baseUsedMemory + LBUG_PAGE_SIZE);
    fh->unpinPage(pageIdx);

    // Once pageIdx is unpinned, pinning page1 succeeds and reads its on-disk data.
    auto* frame1 = fh->pinPage(page1, PageReadPolicy::READ_PAGE);
    ASSERT_NE(frame1, nullptr);
    EXPECT_EQ(std::memcmp(frame1, onDisk1.data(), onDisk1.size()), 0);
    fh->unpinPage(page1);
    fh->removePageFromFrameIfNecessary(pageIdx);
    fh->removePageFromFrameIfNecessary(page1);
    EXPECT_EQ(bm.getUsedMemory(), baseUsedMemory);
}

// Regression for BufferManager dirty eviction write failure unwinding:
// A thrown write error during tryEvictPage() must unlock the victim while keeping it dirty and
// resident, account for earlier evicted pages in the same batch, and unwind the caller's
// reservation and LOCKED target page so retry, removal, and flush complete cleanly.
TEST_F(UpstreamStorageBackportsTest,
    BufferManagerDirtyEvictionWriteErrorKeepsVictimRetryableAndAccountingExact) {
    const auto filePath = (testDirectory / "bm_dirty_evict_io_error.db").string();
    VirtualFileSystem vfs{testDirectory.string()};
    auto faultFS = std::make_unique<FaultInjectingFileSystem>(filePath, testDirectory.string());
    auto* faultFSPtr = faultFS.get();
    vfs.registerFileSystem(std::move(faultFS));

    constexpr uint64_t kMaxDBSize = 2 * LBUG_PAGE_SIZE * StorageConstants::PAGE_GROUP_SIZE;
    // 3 * LBUG_PAGE_SIZE fits 2 resident pages plus the 512-byte eviction queue overhead; pinning
    // a 3rd page deterministically evicts both earlier pages in one batch.
    BufferManager bm{testDirectory.string(), "", 3 * LBUG_PAGE_SIZE, kMaxDBSize, &vfs,
        false /*readOnly*/};
    auto* fh =
        bm.getFileHandle(filePath, FileHandle::O_PERSISTENT_FILE_CREATE_NOT_EXISTS, &vfs, nullptr);

    const auto page0 = fh->addNewPage();
    const auto page1 = fh->addNewPage();
    const auto page2 = fh->addNewPage();
    std::array<uint8_t, LBUG_PAGE_SIZE> init0{}, init1{}, init2{}, dirty1{};
    init0.fill(0x11);
    init1.fill(0x22);
    init2.fill(0x33);
    dirty1.fill(0xDD);
    fh->writePageToFile(init0.data(), page0);
    fh->writePageToFile(init1.data(), page1);
    fh->writePageToFile(init2.data(), page2);

    const auto baseUsedMemory = bm.getUsedMemory();

    // Load page0 (clean) and page1 (dirty) into the pool.
    ASSERT_NE(fh->pinPage(page0, PageReadPolicy::READ_PAGE), nullptr);
    fh->unpinPage(page0);
    auto* frame1 = fh->pinPage(page1, PageReadPolicy::READ_PAGE);
    ASSERT_NE(frame1, nullptr);
    std::memcpy(frame1, dirty1.data(), dirty1.size());
    fh->setLockedPageDirty(page1);
    fh->unpinPage(page1);
    ASSERT_EQ(bm.getUsedMemory(), baseUsedMemory + 2 * LBUG_PAGE_SIZE);

    // Pinning page2 triggers eviction of page0 (clean, succeeds) and page1 (dirty, injected write
    // error).
    faultFSPtr->failNextWrite.store(true, std::memory_order_release);
    EXPECT_THROW(fh->pinPage(page2, PageReadPolicy::READ_PAGE), IOException);

    // Check state and accounting BEFORE retrying:
    // - page0 was evicted cleanly in the same batch and accounted for;
    // - page1 remains UNLOCKED, dirty, and resident with modified data intact;
    // - page2 was unwound back to EVICTED and its reservation freed.
    ASSERT_EQ(fh->getPageState(page0)->getState(), PageState::EVICTED);
    ASSERT_EQ(fh->getPageState(page1)->getState(), PageState::UNLOCKED);
    EXPECT_TRUE(fh->getPageState(page1)->isDirty());
    ASSERT_EQ(fh->getPageState(page2)->getState(), PageState::EVICTED);
    EXPECT_FALSE(fh->getPageState(page2)->isDirty());
    EXPECT_EQ(bm.getUsedMemory(), baseUsedMemory + LBUG_PAGE_SIZE);

    // On-disk page1 was not overwritten by the failed write.
    std::array<uint8_t, LBUG_PAGE_SIZE> diskBuf{};
    fh->readPageFromDisk(diskBuf.data(), page1);
    EXPECT_EQ(diskBuf, init1);

    // Subsequent optimisticRead sees the dirty in-memory contents without spinning.
    std::array<uint8_t, LBUG_PAGE_SIZE> observed1{};
    fh->optimisticReadPage(page1,
        [&](uint8_t* frame) { std::memcpy(observed1.data(), frame, observed1.size()); });
    EXPECT_EQ(observed1, dirty1);

    // Subsequent flush and eviction/retry complete cleanly and persist dirty1 to disk.
    fh->flushAllDirtyPagesInFrames();
    EXPECT_FALSE(fh->getPageState(page1)->isDirty());
    fh->readPageFromDisk(diskBuf.data(), page1);
    EXPECT_EQ(diskBuf, dirty1);

    // Also verify dirty eviction retry under pressure succeeds once writes recover:
    frame1 = fh->pinPage(page1, PageReadPolicy::READ_PAGE);
    std::array<uint8_t, LBUG_PAGE_SIZE> dirty1Retry{};
    dirty1Retry.fill(0xEE);
    std::memcpy(frame1, dirty1Retry.data(), dirty1Retry.size());
    fh->setLockedPageDirty(page1);
    fh->unpinPage(page1);
    ASSERT_NE(fh->pinPage(page0, PageReadPolicy::READ_PAGE), nullptr);
    fh->unpinPage(page0);
    ASSERT_NE(fh->pinPage(page2, PageReadPolicy::READ_PAGE), nullptr);
    fh->unpinPage(page2);
    fh->flushAllDirtyPagesInFrames();
    fh->readPageFromDisk(diskBuf.data(), page1);
    EXPECT_EQ(diskBuf, dirty1Retry);

    fh->removePageFromFrameIfNecessary(page0);
    fh->removePageFromFrameIfNecessary(page1);
    fh->removePageFromFrameIfNecessary(page2);
    EXPECT_EQ(bm.getUsedMemory(), baseUsedMemory);
}

// Regression for partial dictionary reads when ID 0 has a non-zero first offset:
// For bytes "helloworld" and monotone offsets [1, 5], ID 0 must be rejected with StorageException
// across DictionaryChunk and DictionaryColumn lookup/materialization (matching full-scan and
// sanityCheck), while a valid nonzero-ID partial slice continues to succeed.
TEST_F(UpstreamStorageBackportsTest,
    DictionaryRejectsNonZeroFirstOffsetOnIdZeroWhilePreservingNonZeroSlice) {
    auto* mm = database->getMemoryManager();
    auto* sm = database->getStorageManager();

    // 1. In-memory DictionaryChunk path: corrupt monotone offsets [1, 5] over "helloworld".
    {
        DictionaryChunk dict{*mm, 4 /*capacity*/, false /*enableCompression*/,
            ResidencyState::IN_MEMORY};
        ASSERT_EQ(dict.appendString("hello"), 0u);
        ASSERT_EQ(dict.appendString("world"), 1u);
        EXPECT_TRUE(dict.sanityCheck());
        EXPECT_EQ(dict.getString(0), "hello");
        EXPECT_EQ(dict.getString(1), "world");

        dict.getOffsetChunk()->setValue<DictionaryChunk::string_offset_t>(1u, 0u);
        EXPECT_FALSE(dict.sanityCheck());
        EXPECT_THROW(dict.getString(0), StorageException);
        EXPECT_THROW(dict.getStringLength(0), StorageException);
    }

    // 2. Persisted DictionaryColumn partial lookup & partial materialization paths.
    PageManager pageManager{sm->getDataFH()};
    StringColumn col{"dict_first_zero", LogicalType::STRING(), sm->getDataFH(), mm,
        &sm->getShadowFile(), false /*enableCompression*/};

    auto buildPersistedChunk = [&](bool corruptFirstOffset) {
        auto chunk = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::STRING(),
            false /*enableCompression*/, 4 /*capacity*/, ResidencyState::IN_MEMORY,
            true /*hasNullData*/);
        auto chunkState = std::make_shared<DataChunkState>();
        ValueVector vec{LogicalType::STRING(), mm, chunkState};
        chunkState->getSelVectorUnsafe().setSelSize(3);
        StringVector::addString(&vec, 0, "hello");
        StringVector::addString(&vec, 1, "world");
        StringVector::addString(&vec, 2, "world");
        chunk->append(&vec, chunkState->getSelVector());
        auto& strChunk = chunk->cast<StringChunkData>();
        if (corruptFirstOffset) {
            strChunk.getDictionaryChunk()
                .getOffsetChunk()
                ->setValue<DictionaryChunk::string_offset_t>(1u, 0u);
        }
        chunk->flush(pageManager);
        return chunk;
    };

    // Corrupt chunk: bytes "helloworld", offsets [1, 5]; partial read of row 0 (ID 0) must throw
    // instead of silently returning "ello".
    {
        auto corruptChunk = buildPersistedChunk(true /*corruptFirstOffset*/);
        ChunkState state;
        state.column = &col;
        state.segmentStates.resize(1);
        corruptChunk->initializeScanState(state.segmentStates[0], &col);

        // Partial ValueVector lookup -> DictionaryColumn::scan() -> scanOffsets(index=0).
        auto vecState = std::make_shared<DataChunkState>();
        ValueVector outVec{LogicalType::STRING(), mm, vecState};
        vecState->getSelVectorUnsafe().setSelSize(1);
        EXPECT_THROW(col.scan(state, 0 /*startRow*/, 1 /*numRows*/, &outVec, 0 /*offset*/),
            StorageException);

        // Partial chunk materialization -> materializeToStringChunkDictionary() -> scanOffsets(0).
        auto outChunk = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::STRING(),
            false /*enableCompression*/, 4 /*capacity*/, ResidencyState::IN_MEMORY,
            true /*hasNullData*/);
        EXPECT_THROW(col.scan(state, outChunk.get(), 0 /*offsetInChunk*/, 1 /*numValues*/),
            StorageException);
    }

    // Control: valid persisted chunk ["hello", "world", "world"] (offsets [0, 5]); partial slice
    // reading ONLY row 1 (ID 1, nonzero start offset 5) must still succeed on both paths.
    {
        auto validChunk = buildPersistedChunk(false /*corruptFirstOffset*/);
        ChunkState state;
        state.column = &col;
        state.segmentStates.resize(1);
        validChunk->initializeScanState(state.segmentStates[0], &col);

        auto vecState = std::make_shared<DataChunkState>();
        ValueVector outVec{LogicalType::STRING(), mm, vecState};
        vecState->getSelVectorUnsafe().setSelSize(1);
        col.scan(state, 1 /*startRow*/, 1 /*numRows*/, &outVec, 0 /*offset*/);
        EXPECT_EQ(outVec.getValue<ku_string_t>(0).getAsString(), "world");

        auto outChunk = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::STRING(),
            false /*enableCompression*/, 4 /*capacity*/, ResidencyState::IN_MEMORY,
            true /*hasNullData*/);
        col.scan(state, outChunk.get(), 1 /*offsetInChunk*/, 1 /*numValues*/);
        EXPECT_EQ(outChunk->cast<StringChunkData>().getValue<std::string>(0), "world");
    }
}

// Backport regression for LadybugDB/ladybug 71ea08da2f (`StorageValue::replacedAsBoundBy`) +
// NaN-bound zone-map guard in `ColumnConstantPredicate::checkZoneMap`:
// Incremental NaN -> finite writes (in-memory CREATE, multi-segment merge, and in-place
// Column::updateStatistics) must preserve NaN uncertainty until bounds are recomputed from raw
// values (e.g., on flush), and NaN bounds must cause zone-map predicates to return ALWAYS_SCAN.
TEST_F(UpstreamStorageBackportsTest, IncrementalNaNToFiniteWritesPreserveZoneMapBoundsAndEquality) {
    // 1. End-to-end separate CREATE of NaN then finite 5.0 (uncheckpointed + checkpointed/reopened)
    //    for both DOUBLE and FLOAT, checking enable_zone_map=false vs enable_zone_map=true parity.
    execOk("CREATE NODE TABLE NanEqD(k INT64, d DOUBLE, PRIMARY KEY (k));");
    execOk("CREATE (:NanEqD {k: 1, d: CAST('nan' AS DOUBLE)});");
    execOk("CREATE (:NanEqD {k: 2, d: 5.0});");

    execOk("CREATE NODE TABLE NanEqF(k INT64, f FLOAT, PRIMARY KEY (k));");
    execOk("CREATE (:NanEqF {k: 1, f: CAST('nan' AS FLOAT)});");
    execOk("CREATE (:NanEqF {k: 2, f: CAST(5.0 AS FLOAT)});");

    auto assertEqualityParity = [&](const std::string& phase) {
        for (const auto* setting : {"false", "true"}) {
            execOk(std::string("CALL enable_zone_map=") + setting + ";");
            EXPECT_EQ(queryRows("MATCH (t:NanEqD) WHERE t.d = 5.0 RETURN t.k ORDER BY t.k;"),
                (std::vector<std::string>{"2\n"}))
                << phase << " DOUBLE = 5.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:NanEqD) WHERE t.d <> 5.0 RETURN t.k ORDER BY t.k;"),
                (std::vector<std::string>{"1\n"}))
                << phase << " DOUBLE <> 5.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:NanEqF) WHERE t.f = CAST(5.0 AS FLOAT) RETURN t.k;"),
                (std::vector<std::string>{"2\n"}))
                << phase << " FLOAT = 5.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:NanEqF) WHERE t.f <> CAST(5.0 AS FLOAT) RETURN t.k;"),
                (std::vector<std::string>{"1\n"}))
                << phase << " FLOAT <> 5.0 enable_zone_map=" << setting;
        }
    };

    assertEqualityParity("before-checkpoint");
    execOk("CHECKPOINT;");
    reopen();
    assertEqualityParity("after-checkpoint-reopen");

    // 2. Checkpoint all-NaN first, then append finite row + checkpoint + reopen.
    execOk("CREATE NODE TABLE NanThenFinite(k INT64, d DOUBLE, PRIMARY KEY (k));");
    execOk("CREATE (:NanThenFinite {k: 1, d: CAST('nan' AS DOUBLE)});");
    execOk("CHECKPOINT;");
    execOk("CREATE (:NanThenFinite {k: 2, d: 5.0});");
    execOk("CHECKPOINT;");
    reopen();
    for (const auto* setting : {"false", "true"}) {
        execOk(std::string("CALL enable_zone_map=") + setting + ";");
        EXPECT_EQ(queryRows("MATCH (t:NanThenFinite) WHERE t.d = 5.0 RETURN t.k ORDER BY t.k;"),
            (std::vector<std::string>{"2\n"}))
            << "checkpointed-all-NaN-then-finite enable_zone_map=" << setting;
    }

    // 3. Unit check for ColumnChunkStats::update (both overloads) and MergedColumnChunkStats::merge:
    //    NaN bounds stay sticky across merges in either order so legacy NaN bounds cannot be erased
    //    into false finite intervals.
    for (const auto physType : {PhysicalTypeID::DOUBLE, PhysicalTypeID::FLOAT}) {
        const auto nanVal = physType == PhysicalTypeID::DOUBLE ?
                                StorageValue(std::numeric_limits<double>::quiet_NaN()) :
                                StorageValue(std::numeric_limits<float>::quiet_NaN());
        const auto val5 = physType == PhysicalTypeID::DOUBLE ? StorageValue(5.0) :
                                                               StorageValue(5.0f);
        const auto val10 = physType == PhysicalTypeID::DOUBLE ? StorageValue(10.0) :
                                                                StorageValue(10.0f);
        const auto eq5 = physType == PhysicalTypeID::DOUBLE ?
                             ColumnConstantPredicate{"d", ExpressionType::EQUALS, Value(5.0)} :
                             ColumnConstantPredicate{"f", ExpressionType::EQUALS, Value(5.0f)};

        // Single-value update: NaN -> finite and finite -> NaN both preserve NaN uncertainty.
        ColumnChunkStats statsA;
        statsA.update(nanVal, physType);
        statsA.update(val10, physType);
        ASSERT_TRUE(statsA.min.has_value() && statsA.max.has_value());
        EXPECT_TRUE(std::isnan(statsA.min->get<double>()));
        EXPECT_TRUE(std::isnan(statsA.max->get<double>()));
        EXPECT_EQ(eq5.checkZoneMap(MergedColumnChunkStats{statsA, true, false}),
            ZoneMapCheckResult::ALWAYS_SCAN);

        ColumnChunkStats statsB;
        statsB.update(val10, physType);
        statsB.update(nanVal, physType);
        ASSERT_TRUE(statsB.min.has_value() && statsB.max.has_value());
        EXPECT_TRUE(std::isnan(statsB.min->get<double>()));
        EXPECT_TRUE(std::isnan(statsB.max->get<double>()));
        EXPECT_EQ(eq5.checkZoneMap(MergedColumnChunkStats{statsB, true, false}),
            ZoneMapCheckResult::ALWAYS_SCAN);

        // Segment merge: both (legacy [NaN, NaN] then [10, 10]) and ([10, 10] then legacy [NaN, NaN])
        // as well as one-sided legacy [NaN, 5] + [10, 10] must keep NaN and ALWAYS_SCAN for = 5.
        for (const auto& legacyPair : std::array<std::pair<StorageValue, StorageValue>, 3>{
                 {{nanVal, nanVal}, {nanVal, val5}, {val5, nanVal}}}) {
            MergedColumnChunkStats legacyFirst{
                ColumnChunkStats{.max = legacyPair.second, .min = legacyPair.first}, true, false};
            MergedColumnChunkStats finiteSeg{ColumnChunkStats{.max = val10, .min = val10}, true,
                false};
            legacyFirst.merge(finiteSeg, physType);
            EXPECT_TRUE(std::isnan(legacyFirst.stats.min->get<double>()) ||
                        std::isnan(legacyFirst.stats.max->get<double>()));
            EXPECT_EQ(eq5.checkZoneMap(legacyFirst), ZoneMapCheckResult::ALWAYS_SCAN);

            MergedColumnChunkStats finiteFirst{ColumnChunkStats{.max = val10, .min = val10}, true,
                false};
            MergedColumnChunkStats legacySeg{
                ColumnChunkStats{.max = legacyPair.second, .min = legacyPair.first}, true, false};
            finiteFirst.merge(legacySeg, physType);
            EXPECT_TRUE(std::isnan(finiteFirst.stats.min->get<double>()) ||
                        std::isnan(finiteFirst.stats.max->get<double>()));
            EXPECT_EQ(eq5.checkZoneMap(finiteFirst), ZoneMapCheckResult::ALWAYS_SCAN);
        }
    }

    // 4. Unit check for Column::updateStatistics on an UNCOMPRESSED legacy metadata entry:
    //    in-place updates with [10, 10] must preserve NaN uncertainty instead of narrowing to [10, 10].
    {
        struct TestStatsColumn final : Column {
            using Column::Column;
            using Column::updateStatistics;
        };
        auto* sm = database->getStorageManager();
        auto* mm = database->getMemoryManager();
        TestStatsColumn doubleCol{"nan_stats_col", LogicalType::DOUBLE(), sm->getDataFH(), mm,
            &sm->getShadowFile(), false /*enableCompression*/, false /*requireNullColumn*/};
        const StorageValue nanVal(std::numeric_limits<double>::quiet_NaN());
        const StorageValue val5(5.0);
        const StorageValue val10(10.0);
        ColumnConstantPredicate eq5{"d", ExpressionType::EQUALS, Value(5.0)};

        ColumnChunkMetadata metaBothNan(0 /*pageIdx*/, 1 /*numPages*/, 3 /*numValues*/,
            CompressionMetadata(nanVal, nanVal, CompressionType::UNCOMPRESSED));
        doubleCol.updateStatistics(metaBothNan, 3, val10, val10);
        EXPECT_TRUE(std::isnan(metaBothNan.compMeta.min.get<double>()));
        EXPECT_TRUE(std::isnan(metaBothNan.compMeta.max.get<double>()));
        EXPECT_EQ(eq5.checkZoneMap(MergedColumnChunkStats{
                      ColumnChunkStats{.max = metaBothNan.compMeta.max,
                          .min = metaBothNan.compMeta.min},
                      true, false}),
            ZoneMapCheckResult::ALWAYS_SCAN);

        ColumnChunkMetadata metaMinNan(0 /*pageIdx*/, 1 /*numPages*/, 3 /*numValues*/,
            CompressionMetadata(nanVal, val5, CompressionType::UNCOMPRESSED));
        doubleCol.updateStatistics(metaMinNan, 3, val10, val10);
        EXPECT_TRUE(std::isnan(metaMinNan.compMeta.min.get<double>()));
        EXPECT_EQ(metaMinNan.compMeta.max.get<double>(), 10.0);
        EXPECT_EQ(eq5.checkZoneMap(MergedColumnChunkStats{
                      ColumnChunkStats{.max = metaMinNan.compMeta.max,
                          .min = metaMinNan.compMeta.min},
                      true, false}),
            ZoneMapCheckResult::ALWAYS_SCAN);
    }

    // 5. Real ColumnChunkData (in-memory + on-disk) and multi-segment ColumnChunk stats merges,
    //    plus verification that flushing from raw values recomputes tight finite bounds [5, 10].
    {
        auto* mm = database->getMemoryManager();
        auto* sm = database->getStorageManager();
        PageManager pageManager{sm->getDataFH()};
        for (const auto physType : {PhysicalTypeID::DOUBLE, PhysicalTypeID::FLOAT}) {
            const auto logicalType =
                physType == PhysicalTypeID::DOUBLE ? LogicalType::DOUBLE() : LogicalType::FLOAT();
            const auto nanVal = physType == PhysicalTypeID::DOUBLE ?
                                    StorageValue(std::numeric_limits<double>::quiet_NaN()) :
                                    StorageValue(std::numeric_limits<float>::quiet_NaN());
            const auto val10 = physType == PhysicalTypeID::DOUBLE ? StorageValue(10.0) :
                                                                    StorageValue(10.0f);
            const auto eq5 = physType == PhysicalTypeID::DOUBLE ?
                                 ColumnConstantPredicate{"d", ExpressionType::EQUALS, Value(5.0)} :
                                 ColumnConstantPredicate{"f", ExpressionType::EQUALS, Value(5.0f)};

            // 5a. ColumnChunkData::getMergedColumnChunkStats() combining on-disk {NaN, NaN} with
            //     in-memory [10.0] on the same chunk.
            ColumnChunkMetadata legacyDiskMeta(0 /*pageIdx*/, 1 /*numPages*/, 3 /*numValues*/,
                CompressionMetadata(nanVal, nanVal, CompressionType::UNCOMPRESSED));
            ColumnChunkMetadata finiteDiskMeta(0 /*pageIdx*/, 1 /*numPages*/, 1 /*numValues*/,
                CompressionMetadata(val10, val10, CompressionType::UNCOMPRESSED));
            {
                struct HybridColumnChunkData final : ColumnChunkData {
                    HybridColumnChunkData(MemoryManager& mm, LogicalType type,
                        const ColumnChunkMetadata& meta, StorageValue inMemBound,
                        PhysicalTypeID physType)
                        : ColumnChunkData(mm, std::move(type), false /*enableCompression*/, meta,
                              false /*hasNullData*/, false /*initializeToZero*/) {
                        inMemoryStats.update(inMemBound, physType);
                    }
                };
                HybridColumnChunkData hybridDiskLegacy(*mm, logicalType.copy(), legacyDiskMeta,
                    val10, physType);
                const auto mergedA = hybridDiskLegacy.getMergedColumnChunkStats();
                EXPECT_TRUE(std::isnan(mergedA.stats.min->get<double>()) &&
                            std::isnan(mergedA.stats.max->get<double>()));
                EXPECT_EQ(eq5.checkZoneMap(mergedA), ZoneMapCheckResult::ALWAYS_SCAN);

                HybridColumnChunkData hybridMemNaN(*mm, logicalType.copy(), finiteDiskMeta, nanVal,
                    physType);
                const auto mergedB = hybridMemNaN.getMergedColumnChunkStats();
                EXPECT_TRUE(std::isnan(mergedB.stats.min->get<double>()) &&
                            std::isnan(mergedB.stats.max->get<double>()));
                EXPECT_EQ(eq5.checkZoneMap(mergedB), ZoneMapCheckResult::ALWAYS_SCAN);
            }

            auto makeLegacyOnDisk = [&]() {
                return ColumnChunkFactory::createColumnChunkData(*mm, logicalType.copy(),
                    false /*enableCompression*/, legacyDiskMeta, false /*hasNullData*/,
                    false /*initializeToZero*/);
            };
            auto makeFiniteOnDisk = [&]() {
                return ColumnChunkFactory::createColumnChunkData(*mm, logicalType.copy(),
                    false /*enableCompression*/, finiteDiskMeta, false /*hasNullData*/,
                    false /*initializeToZero*/);
            };

            // 5b. ColumnChunk::getMergedColumnChunkStats() in both segment orders.
            {
                std::vector<std::unique_ptr<ColumnChunkData>> segsLegacyFirst;
                segsLegacyFirst.push_back(makeLegacyOnDisk());
                segsLegacyFirst.push_back(makeFiniteOnDisk());
                ColumnChunk ccLegacyFirst(false, std::move(segsLegacyFirst));
                const auto merged = ccLegacyFirst.getMergedColumnChunkStats();
                EXPECT_TRUE(std::isnan(merged.stats.min->get<double>()) ||
                            std::isnan(merged.stats.max->get<double>()));
                EXPECT_EQ(eq5.checkZoneMap(merged), ZoneMapCheckResult::ALWAYS_SCAN);
            }
            {
                std::vector<std::unique_ptr<ColumnChunkData>> segsFiniteFirst;
                segsFiniteFirst.push_back(makeFiniteOnDisk());
                segsFiniteFirst.push_back(makeLegacyOnDisk());
                ColumnChunk ccFiniteFirst(false, std::move(segsFiniteFirst));
                const auto merged = ccFiniteFirst.getMergedColumnChunkStats();
                EXPECT_TRUE(std::isnan(merged.stats.min->get<double>()) ||
                            std::isnan(merged.stats.max->get<double>()));
                EXPECT_EQ(eq5.checkZoneMap(merged), ZoneMapCheckResult::ALWAYS_SCAN);
            }

            // 5c. Flushing a chunk with [NaN, 5.0, NULL, 10.0] recomputes exact finite bounds [5, 10].
            auto chunkToFlush = ColumnChunkFactory::createColumnChunkData(*mm, logicalType.copy(),
                true /*enableCompression*/, 4 /*capacity*/, ResidencyState::IN_MEMORY,
                true /*hasNullData*/);
            if (physType == PhysicalTypeID::DOUBLE) {
                chunkToFlush->setValue<double>(std::numeric_limits<double>::quiet_NaN(), 0);
                chunkToFlush->setValue<double>(5.0, 1);
                chunkToFlush->getNullData()->setNull(2, true);
                chunkToFlush->setValue<double>(10.0, 3);
            } else {
                chunkToFlush->setValue<float>(std::numeric_limits<float>::quiet_NaN(), 0);
                chunkToFlush->setValue<float>(5.0f, 1);
                chunkToFlush->getNullData()->setNull(2, true);
                chunkToFlush->setValue<float>(10.0f, 3);
            }
            chunkToFlush->setNumValues(4);
            chunkToFlush->getNullData()->setNumValues(4);
            chunkToFlush->flush(pageManager);
            const auto& flushedCompMeta = chunkToFlush->getMetadata().compMeta;
            EXPECT_EQ(flushedCompMeta.min.get<double>(), 5.0);
            EXPECT_EQ(flushedCompMeta.max.get<double>(), 10.0);
            EXPECT_EQ(eq5.checkZoneMap(chunkToFlush->getMergedColumnChunkStats()),
                ZoneMapCheckResult::ALWAYS_SCAN);
        }
    }
}

// Cross-version regression test using a real database written by the pre-fix base engine
// (`c0262a9469`) with default compression enabled. That writer persisted table `LegacyNan`
// containing rows [(1, NaN, NaN), (2, 5.0, 5.0f), (3, 2.0, 2.0f), (4, NULL, NULL)] with
// UNCOMPRESSED metadata bounds [min=NaN, max=5.0] for both DOUBLE and FLOAT columns.
// Opening that database with the candidate, appending (5, 10.0, 10.0f), and querying = 5.0 / = 2.0
// must return exact keys with zone maps disabled and enabled, both before and after
// CHECKPOINT + reopen.
TEST_F(UpstreamStorageBackportsTest, LegacyWriterMixedNaNDatabaseSurvivesAppendAndCheckpoint) {
    const auto fixtureGzPath =
        std::filesystem::path(LBUG_STORAGE_TESTDATA_DIR) / "legacy_nan_mixed_c0262a9469.lbug.gz";
    ASSERT_TRUE(std::filesystem::exists(fixtureGzPath))
        << "Missing legacy fixture: " << fixtureGzPath;

    std::ifstream in(fixtureGzPath, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(in.is_open());
    const auto gzSize = static_cast<size_t>(in.tellg());
    ASSERT_GT(gzSize, MiniZStream::GZIP_HEADER_MINSIZE + MiniZStream::GZIP_FOOTER_SIZE);
    in.seekg(0, std::ios::beg);
    std::vector<char> gzBytes(gzSize);
    ASSERT_TRUE(in.read(gzBytes.data(), static_cast<std::streamsize>(gzSize)).good());

    uint32_t rawSize = 0;
    std::memcpy(&rawSize, gzBytes.data() + gzSize - 4, sizeof(rawSize));
    ASSERT_GT(rawSize, 0u);
    std::vector<char> rawBytes(rawSize);
    MiniZStream stream;
    stream.Decompress(gzBytes.data(), gzBytes.size(), rawBytes.data(), rawBytes.size());

    conn.reset();
    database.reset();
    databasePath = (testDirectory / "legacy_nan_mixed_c0262a9469.lbug").string();
    {
        std::ofstream out(databasePath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        ASSERT_TRUE(out.write(rawBytes.data(), static_cast<std::streamsize>(rawBytes.size())).good());
    }

    reopen();

    auto assertLegacyRows = [&](const std::string& phase, bool hasAppended10) {
        const auto expectedNeq5 = hasAppended10 ?
                                      std::vector<std::string>{"1\n", "3\n", "5\n"} :
                                      std::vector<std::string>{"1\n", "3\n"};
        for (const auto* setting : {"false", "true"}) {
            execOk(std::string("CALL enable_zone_map=") + setting + ";");
            EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.d = 5.0 RETURN t.k ORDER BY t.k;"),
                (std::vector<std::string>{"2\n"}))
                << phase << " DOUBLE = 5.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.d = 2.0 RETURN t.k ORDER BY t.k;"),
                (std::vector<std::string>{"3\n"}))
                << phase << " DOUBLE = 2.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.d <> 5.0 RETURN t.k ORDER BY t.k;"),
                expectedNeq5)
                << phase << " DOUBLE <> 5.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.d IS NULL RETURN t.k ORDER BY t.k;"),
                (std::vector<std::string>{"4\n"}))
                << phase << " DOUBLE IS NULL enable_zone_map=" << setting;

            EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.f = CAST(5.0 AS FLOAT) "
                                "RETURN t.k ORDER BY t.k;"),
                (std::vector<std::string>{"2\n"}))
                << phase << " FLOAT = 5.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.f = CAST(2.0 AS FLOAT) "
                                "RETURN t.k ORDER BY t.k;"),
                (std::vector<std::string>{"3\n"}))
                << phase << " FLOAT = 2.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.f <> CAST(5.0 AS FLOAT) "
                                "RETURN t.k ORDER BY t.k;"),
                expectedNeq5)
                << phase << " FLOAT <> 5.0 enable_zone_map=" << setting;
            EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.f IS NULL RETURN t.k ORDER BY t.k;"),
                (std::vector<std::string>{"4\n"}))
                << phase << " FLOAT IS NULL enable_zone_map=" << setting;

            if (hasAppended10) {
                EXPECT_EQ(
                    queryRows("MATCH (t:LegacyNan) WHERE t.d = 10.0 RETURN t.k ORDER BY t.k;"),
                    (std::vector<std::string>{"5\n"}))
                    << phase << " DOUBLE = 10.0 enable_zone_map=" << setting;
                EXPECT_EQ(queryRows("MATCH (t:LegacyNan) WHERE t.f = CAST(10.0 AS FLOAT) "
                                    "RETURN t.k ORDER BY t.k;"),
                    (std::vector<std::string>{"5\n"}))
                    << phase << " FLOAT = 10.0 enable_zone_map=" << setting;
            }
        }
    };

    assertLegacyRows("legacy-opened-before-append", false);

    execOk("CREATE (:LegacyNan {k: 5, d: 10.0, f: CAST(10.0 AS FLOAT)});");
    assertLegacyRows("after-append-before-checkpoint", true);

    execOk("CHECKPOINT;");
    reopen();
    assertLegacyRows("after-checkpoint-reopen", true);
}

} // namespace
} // namespace testing
} // namespace lbug
