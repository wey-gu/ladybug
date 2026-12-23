#include <filesystem>

#include "api_test/api_test.h"
#include "common/exception/buffer_manager.h"
#include "common/system_config.h"
#include "storage/storage_utils.h"

using namespace lbug::common;
using namespace lbug::testing;
using namespace lbug::main;

class SystemConfigTest : public ApiTest {
    void SetUp() override { BaseGraphTest::SetUp(); }
};

void assertQuery(QueryResult& result) {
    auto a = result.toString();
    ASSERT_TRUE(result.isSuccess()) << result.toString();
}

TEST_F(SystemConfigTest, testAccessMode) {
    systemConfig->readOnly = false;
    auto db = std::make_unique<Database>(databasePath, *systemConfig);
    auto con = std::make_unique<Connection>(db.get());
    assertQuery(
        *con->query("CREATE NODE TABLE Person1(name STRING, age INT64, PRIMARY KEY(name))"));
    assertQuery(*con->query("CREATE (:Person1 {name: 'Alice', age: 25})"));
    assertQuery(*con->query("MATCH (:Person1) RETURN COUNT(*)"));
    db.reset();
    systemConfig->readOnly = true;
    if (databasePath == "" || databasePath == ":memory:") {
        EXPECT_THROW(auto db2 = std::make_unique<Database>("", *systemConfig), Exception);
        EXPECT_THROW(auto db2 = std::make_unique<Database>(":memory:", *systemConfig), Exception);
        return;
    }
    std::unique_ptr<Database> db2;
    std::unique_ptr<Connection> con2;
    EXPECT_NO_THROW(db2 = std::make_unique<Database>(databasePath, *systemConfig));
    EXPECT_NO_THROW(con2 = std::make_unique<Connection>(db2.get()));
    ASSERT_FALSE(con2->query("DROP TABLE Person")->isSuccess());
    EXPECT_NO_THROW(con2->query("MATCH (:Person) RETURN COUNT(*)"));
}

TEST_F(SystemConfigTest, testSpillToDisk) {
    systemConfig->readOnly = false;
    auto db = std::make_unique<Database>(databasePath, *systemConfig);
    auto con = std::make_unique<Connection>(db.get());
    if (databasePath == "" || databasePath == ":memory:") {
        auto res = con->query("CALL spill_to_disk=true;");
        ASSERT_FALSE(res->isSuccess());
        ASSERT_EQ(res->toString(),
            "Runtime exception: Cannot set spill_to_disk to true for an in-memory database!");
    } else {
        ASSERT_TRUE(con->query("CALL spill_to_disk=true;"));
        ASSERT_TRUE(con->query("CALL spill_to_disk=false;"));
    }
    db.reset();
    systemConfig->readOnly = true;
    if (databasePath == "" || databasePath == ":memory:") {
        EXPECT_THROW(auto db2 = std::make_unique<Database>("", *systemConfig), Exception);
        EXPECT_THROW(auto db2 = std::make_unique<Database>(":memory:", *systemConfig), Exception);
        return;
    }
    std::unique_ptr<Database> db2;
    std::unique_ptr<Connection> con2;
    EXPECT_NO_THROW(db2 = std::make_unique<Database>(databasePath, *systemConfig));
    EXPECT_NO_THROW(con2 = std::make_unique<Connection>(db2.get()));
    auto result = con2->query("CALL spill_to_disk=true;");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->toString(),
        "Runtime exception: Cannot set spill_to_disk to true for a read only database!");
}

TEST_F(SystemConfigTest, testMaxDBSize) {
    systemConfig->maxDBSize = 1024;
    try {
        auto db = std::make_unique<Database>(databasePath, *systemConfig);
    } catch (const BufferManagerException& e) {
        ASSERT_EQ(std::string(e.what()),
            "Buffer manager exception: The given max db size should be at least " +
                std::to_string(2 * LBUG_PAGE_SIZE * StorageConstants::PAGE_GROUP_SIZE) + " bytes.");
    }
    systemConfig->maxDBSize = 2 * LBUG_PAGE_SIZE * StorageConstants::PAGE_GROUP_SIZE + 1;
    try {
        auto db = std::make_unique<Database>(databasePath, *systemConfig);
    } catch (const BufferManagerException& e) {
        ASSERT_EQ(std::string(e.what()),
            "Buffer manager exception: The given max db size should be a power of 2.");
    }
    systemConfig->maxDBSize = 2 * LBUG_PAGE_SIZE * StorageConstants::PAGE_GROUP_SIZE;
    try {
        auto db = std::make_unique<Database>(databasePath, *systemConfig);
    } catch (const BufferManagerException& e) {
        ASSERT_EQ(std::string(e.what()),
            "Buffer manager exception: No more frame groups can be added to the allocator.");
    }
}

TEST_F(SystemConfigTest, testRepeatedCheckpointsDoNotExhaustMaxDBSize) {
    // Adapted from https://github.com/LadybugDB/ladybug/pull/925. A shadow file
    // must not consume fresh VM frame groups on every checkpoint.
    if (databasePath == "" || databasePath == ":memory:") {
        GTEST_SKIP();
    }
    systemConfig->maxDBSize = 64 * 1024 * 1024;
    auto db = std::make_unique<Database>(databasePath, *systemConfig);
    auto con = std::make_unique<Connection>(db.get());
    assertQuery(*con->query("CREATE NODE TABLE Node(id STRING, payload STRING, PRIMARY KEY(id))"));
    const auto shadowPath = lbug::storage::StorageUtils::getShadowFilePath(databasePath);
    for (auto i = 0; i < 50; ++i) {
        auto res = con->query("MERGE (n:Node {id: 'node-" + std::to_string(i % 10) +
                              "'}) ON CREATE SET n.payload = 'initial' ON MATCH SET n.payload = '" +
                              std::to_string(i / 10) + "'");
        ASSERT_TRUE(res->isSuccess()) << res->toString();
        auto checkpoint = con->query("CHECKPOINT");
        ASSERT_TRUE(checkpoint->isSuccess()) << checkpoint->toString();
        ASSERT_FALSE(std::filesystem::exists(shadowPath));
    }
    // Also cover explicit checkpoints without intervening writes.
    for (auto i = 0; i < 16; ++i) {
        auto checkpoint = con->query("CHECKPOINT");
        ASSERT_TRUE(checkpoint->isSuccess()) << checkpoint->toString();
        ASSERT_FALSE(std::filesystem::exists(shadowPath));
    }
    con.reset();
    db.reset();
    db = std::make_unique<Database>(databasePath, *systemConfig);
    con = std::make_unique<Connection>(db.get());
    auto count = con->query("MATCH (n:Node) RETURN COUNT(*)");
    ASSERT_TRUE(count->isSuccess()) << count->toString();
    ASSERT_EQ(TestHelper::convertResultToString(*count), std::vector<std::string>{"10"});
    auto latest = con->query("MATCH (n:Node) WHERE n.payload = '4' RETURN COUNT(*)");
    ASSERT_TRUE(latest->isSuccess()) << latest->toString();
    ASSERT_EQ(TestHelper::convertResultToString(*latest), std::vector<std::string>{"10"});
}

TEST_F(SystemConfigTest, testBufferPoolSize) {
    systemConfig->bufferPoolSize = 1024;
    try {
        auto db = std::make_unique<Database>(databasePath, *systemConfig);
    } catch (const BufferManagerException& e) {
        ASSERT_EQ(std::string(e.what()),
            "Buffer manager exception: The given buffer pool size should be at least " +
                std::to_string(LBUG_PAGE_SIZE) + " bytes.");
    }
    systemConfig->bufferPoolSize = TestHelper::DEFAULT_BUFFER_POOL_SIZE_FOR_TESTING;
    EXPECT_NO_THROW(auto db = std::make_unique<Database>(databasePath, *systemConfig));
}
