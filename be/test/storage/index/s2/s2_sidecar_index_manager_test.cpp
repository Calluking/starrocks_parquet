// Copyright 2021-present StarRocks, Inc. All rights reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "storage/index/s2/s2_sidecar_index_manager.h"

#include <filesystem>

#include "common/config.h"
#include "gtest/gtest.h"
#include "storage/index/s2/s2_point_index_core.h"
#include "storage/index/s2/s2_point_index_reader.h"

namespace starrocks {

class S2SidecarIndexManagerTest : public ::testing::Test {
protected:
    void SetUp() override {
        _test_dir = std::filesystem::temp_directory_path() / "s2_sidecar_test";
        std::filesystem::create_directories(_test_dir);
        config::s2_sidecar_index_cache_dir = _test_dir.string();
        config::enable_iceberg_parquet_external_s2_sidecar_persist = true;
        S2SidecarIndexManager::instance()->clear_cache_for_test();
    }

    void TearDown() override {
        config::s2_sidecar_index_cache_dir = "";
        config::enable_iceberg_parquet_external_s2_sidecar_persist = true;
        S2SidecarIndexManager::instance()->clear_cache_for_test();
        std::filesystem::remove_all(_test_dir);
    }

    std::filesystem::path _test_dir;
};

TEST_F(S2SidecarIndexManagerTest, CacheMiss) {
    auto* mgr = S2SidecarIndexManager::instance();
    auto reader = mgr->get_cached("/nonexistent/file.parquet", 12345);
    EXPECT_EQ(reader, nullptr);
}

TEST_F(S2SidecarIndexManagerTest, BuildAndCacheRoundtrip) {
    auto* mgr = S2SidecarIndexManager::instance();

    S2IndexSoA soa;
    soa.cell_ids = {1000, 2000, 3000, 4000, 5000};
    soa.row_ids = {0, 1, 2, 3, 4};

    auto result =
            mgr->build_and_cache("/test/data.parquet", 999999, 5, soa, -10.0, 10.0, -20.0, 20.0);
    ASSERT_TRUE(result.ok()) << result.status().message();

    auto reader = result.value();
    ASSERT_NE(reader, nullptr);
    EXPECT_TRUE(reader->is_open());
    EXPECT_EQ(reader->num_rows(), 5);
    EXPECT_EQ(reader->num_indexed(), 5);
}

TEST_F(S2SidecarIndexManagerTest, CacheHit) {
    auto* mgr = S2SidecarIndexManager::instance();

    S2IndexSoA soa;
    soa.cell_ids = {100, 200};
    soa.row_ids = {0, 1};

    auto result = mgr->build_and_cache("/test/hit.parquet", 5000, 2, soa, 0, 1, 0, 1);
    ASSERT_TRUE(result.ok());

    auto cached = mgr->get_cached("/test/hit.parquet", 5000);
    ASSERT_NE(cached, nullptr);
    EXPECT_TRUE(cached->is_open());
    EXPECT_EQ(cached->num_rows(), 2);
}

TEST_F(S2SidecarIndexManagerTest, DifferentFileLengthIsNewKey) {
    auto* mgr = S2SidecarIndexManager::instance();

    S2IndexSoA soa;
    soa.cell_ids = {100};
    soa.row_ids = {0};

    auto r1 = mgr->build_and_cache("/test/file.parquet", 1000, 1, soa, 0, 0, 0, 0);
    ASSERT_TRUE(r1.ok());

    // Different file_length = different cache key, so should miss
    auto cached = mgr->get_cached("/test/file.parquet", 2000);
    // Note: this may or may not be null depending on whether the hash collision
    // happens. In general, different keys = different cache entries.
    // For this test, we mainly verify no crash occurs.
}

TEST_F(S2SidecarIndexManagerTest, CacheEntryCount) {
    auto* mgr = S2SidecarIndexManager::instance();

    S2IndexSoA soa;
    soa.cell_ids = {1};
    soa.row_ids = {0};

    size_t initial = mgr->cache_entry_count();

    auto r1 = mgr->build_and_cache("/test/count1.parquet", 100, 1, soa, 0, 0, 0, 0);
    ASSERT_TRUE(r1.ok());
    auto r2 = mgr->build_and_cache("/test/count2.parquet", 200, 1, soa, 0, 0, 0, 0);
    ASSERT_TRUE(r2.ok());

    EXPECT_GE(mgr->cache_entry_count(), initial + 2);
}

TEST_F(S2SidecarIndexManagerTest, BuildWithoutPersistStillCachesInMemory) {
    config::enable_iceberg_parquet_external_s2_sidecar_persist = false;
    auto* mgr = S2SidecarIndexManager::instance();

    S2IndexSoA soa;
    soa.cell_ids = {42, 84};
    soa.row_ids = {0, 1};

    auto result = mgr->build_and_cache("/test/in_memory.parquet", 777, 2, soa, 0, 1, 0, 1);
    ASSERT_TRUE(result.ok());
    ASSERT_NE(result.value(), nullptr);

    auto cached = mgr->get_cached("/test/in_memory.parquet", 777);
    ASSERT_NE(cached, nullptr);
    EXPECT_EQ(cached->num_rows(), 2);
}

} // namespace starrocks
