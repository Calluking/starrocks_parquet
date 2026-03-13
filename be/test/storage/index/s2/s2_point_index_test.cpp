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

#include <chrono>
#include <filesystem>
#include <fstream>

#include "base/hash/crc32c.h"
#include "base/string/slice.h"
#include "base/testutil/assert.h"
#include "geo/geo_types.h"
#include "gtest/gtest.h"
#include "storage/index/s2/s2_index_filter.h"
#include "storage/index/s2/s2_point_index_reader.h"
#include "storage/index/s2/s2_point_index_writer.h"

namespace starrocks {

class S2PointIndexTest : public ::testing::Test {
protected:
    void SetUp() override {
        _test_dir = std::filesystem::temp_directory_path() / "s2_point_index_test";
        std::filesystem::create_directories(_test_dir);
    }

    void TearDown() override { std::filesystem::remove_all(_test_dir); }

    std::string encode_point(double lng, double lat) {
        GeoPoint point;
        point.from_coord(lng, lat);
        std::string buf;
        point.encode_to(&buf);
        return buf;
    }

    std::filesystem::path _test_dir;
};

TEST_F(S2PointIndexTest, WriteReadRoundtrip) {
    std::string file_path = (_test_dir / "test.s2pi").string();

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    // Add 3 points: New York, London, Tokyo
    std::string ny = encode_point(-74.006, 40.7128);
    std::string london = encode_point(-0.1278, 51.5074);
    std::string tokyo = encode_point(139.6917, 35.6895);

    std::vector<Slice> values;
    values.emplace_back(ny);
    values.emplace_back(london);
    values.emplace_back(tokyo);

    writer->add_values(values.data(), values.size());

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));
    ASSERT_GT(index_size, 0);

    // Read back
    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));
    ASSERT_TRUE(reader->is_open());
    ASSERT_EQ(reader->num_rows(), 3);
    ASSERT_EQ(reader->num_indexed(), 3);
}

TEST_F(S2PointIndexTest, WriteWithNulls) {
    std::string file_path = (_test_dir / "test_nulls.s2pi").string();

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    std::string ny = encode_point(-74.006, 40.7128);
    Slice slice(ny);
    writer->add_values(&slice, 1);
    writer->add_nulls(3);

    std::string london = encode_point(-0.1278, 51.5074);
    Slice slice2(london);
    writer->add_values(&slice2, 1);

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));

    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));
    ASSERT_EQ(reader->num_rows(), 5);
    ASSERT_EQ(reader->num_indexed(), 2);
}

TEST_F(S2PointIndexTest, EmptyIndex) {
    std::string file_path = (_test_dir / "test_empty.s2pi").string();

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));

    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));
    ASSERT_EQ(reader->num_rows(), 0);
    ASSERT_EQ(reader->num_indexed(), 0);
}

TEST_F(S2PointIndexTest, QueryWithCovering) {
    std::string file_path = (_test_dir / "test_query.s2pi").string();

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    // Add points in a small area around (0, 0)
    for (int i = 0; i < 10; i++) {
        double lng = 0.001 * i;
        double lat = 0.001 * i;
        std::string encoded = encode_point(lng, lat);
        Slice slice(encoded);
        writer->add_values(&slice, 1);
    }

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));

    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));

    auto covering_opt = S2IndexFilter::compute_covering(
            "POLYGON ((-0.001 -0.001, 0.01 -0.001, 0.01 0.01, -0.001 0.01, -0.001 -0.001))");
    ASSERT_TRUE(covering_opt.has_value());
    auto& covering = *covering_opt;

    std::vector<uint32_t> row_ids;
    ASSERT_OK(reader->query(covering, &row_ids));
    ASSERT_GT(row_ids.size(), 0);
}

TEST_F(S2PointIndexTest, BboxOverlaps) {
    std::string file_path = (_test_dir / "test_bbox.s2pi").string();

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    std::string ny = encode_point(-74.006, 40.7128);
    Slice slice(ny);
    writer->add_values(&slice, 1);

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));

    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));

    // Overlapping bbox
    ASSERT_TRUE(reader->bbox_overlaps(40.0, 41.0, -75.0, -73.0));
    // Non-overlapping bbox
    ASSERT_FALSE(reader->bbox_overlaps(0.0, 1.0, 0.0, 1.0));
}

TEST_F(S2PointIndexTest, BadMagic) {
    std::string file_path = (_test_dir / "test_bad_magic.s2pi").string();

    // Write garbage
    std::ofstream out(file_path, std::ios::binary);
    uint32_t bad_magic = 0xDEADBEEF;
    out.write(reinterpret_cast<const char*>(&bad_magic), sizeof(bad_magic));
    for (int i = 0; i < 40; i++) {
        char zero = 0;
        out.write(&zero, 1);
    }
    uint32_t checksum = 0;
    out.write(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
    out.close();

    auto reader = std::make_unique<S2PointIndexReader>();
    Status st = reader->open(file_path);
    ASSERT_TRUE(st.is_corruption());
}

TEST_F(S2PointIndexTest, S2IndexFilterCovering) {
    auto result = S2IndexFilter::compute_covering("POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))");
    ASSERT_TRUE(result.has_value());
    ASSERT_GT(result->size(), 0);
}

TEST_F(S2PointIndexTest, S2IndexFilterBbox) {
    auto result = S2IndexFilter::compute_bbox("POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))");
    ASSERT_TRUE(result.has_value());
    ASSERT_LE(result->min_lat, 0.0);
    ASSERT_GE(result->max_lat, 1.0);
    ASSERT_LE(result->min_lng, 0.0);
    ASSERT_GE(result->max_lng, 1.0);
}

TEST_F(S2PointIndexTest, S2IndexFilterInvalidWkt) {
    auto result = S2IndexFilter::compute_covering("INVALID WKT");
    ASSERT_FALSE(result.has_value());
}

TEST_F(S2PointIndexTest, S2IndexFilterCircleCovering) {
    auto result = S2IndexFilter::compute_covering("CIRCLE ((0.5 0.5), 50000)");
    ASSERT_TRUE(result.has_value());
    ASSERT_GT(result->size(), 0);
}

TEST_F(S2PointIndexTest, S2IndexFilterCircleBbox) {
    auto result = S2IndexFilter::compute_bbox("CIRCLE ((0.5 0.5), 50000)");
    ASSERT_TRUE(result.has_value());
    // The center is at (0.5, 0.5) with 50km radius, bbox should contain center
    ASSERT_LE(result->min_lat, 0.5);
    ASSERT_GE(result->max_lat, 0.5);
    ASSERT_LE(result->min_lng, 0.5);
    ASSERT_GE(result->max_lng, 0.5);
}

TEST_F(S2PointIndexTest, S2IndexFilterCircleCoveringAndBbox) {
    auto result = S2IndexFilter::compute_covering_and_bbox("CIRCLE ((0.5 0.5), 50000)");
    ASSERT_TRUE(result.has_value());
    ASSERT_GT(result->covering.size(), 0);
    ASSERT_LE(result->bbox.min_lat, 0.5);
    ASSERT_GE(result->bbox.max_lat, 0.5);
}

TEST_F(S2PointIndexTest, V3FormatWrittenCorrectly) {
    std::string file_path = (_test_dir / "test_v3.s2pi").string();

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    std::string ny = encode_point(-74.006, 40.7128);
    Slice slice(ny);
    writer->add_values(&slice, 1);

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));

    // Verify the file header has version 3
    std::ifstream in(file_path, std::ios::binary);
    ASSERT_TRUE(in.is_open());
    uint32_t magic, version;
    in.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    in.read(reinterpret_cast<char*>(&version), sizeof(version));
    ASSERT_EQ(magic, S2PI_MAGIC);
    ASSERT_EQ(version, S2PI_VERSION_V3);
}

TEST_F(S2PointIndexTest, QueryWithCircleCovering) {
    std::string file_path = (_test_dir / "test_circle_query.s2pi").string();

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    // Add points in a small area around (0.5, 0.5)
    for (int i = 0; i < 10; i++) {
        double lng = 0.5 + 0.001 * i;
        double lat = 0.5 + 0.001 * i;
        std::string encoded = encode_point(lng, lat);
        Slice slice(encoded);
        writer->add_values(&slice, 1);
    }

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));

    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));

    // Use a circle centered at (0.5, 0.5) with 50km radius
    auto covering_opt = S2IndexFilter::compute_covering("CIRCLE ((0.5 0.5), 50000)");
    ASSERT_TRUE(covering_opt.has_value());
    auto& covering = *covering_opt;

    std::vector<uint32_t> row_ids;
    ASSERT_OK(reader->query(covering, &row_ids));
    ASSERT_GT(row_ids.size(), 0);
}

TEST_F(S2PointIndexTest, V2BackwardCompat) {
    std::string file_path = (_test_dir / "test_v2_compat.s2pi").string();

    // Manually build a v2 file with 2 entries (AoS interleaved format)
    constexpr size_t HEADER_SIZE = 48;
    constexpr size_t FOOTER_SIZE = 4;
    constexpr size_t ENTRY_SIZE = 12;
    uint32_t num_indexed = 2;

    // Fabricate two S2IndexEntry values (sorted by cell_id)
    uint64_t cell_id_a = 1000;
    uint32_t row_id_a = 0;
    uint64_t cell_id_b = 2000;
    uint32_t row_id_b = 1;

    size_t data_size = HEADER_SIZE + ENTRY_SIZE * num_indexed;
    size_t total_size = data_size + FOOTER_SIZE;
    std::string buf(total_size, '\0');
    char* ptr = buf.data();

    uint32_t magic = S2PI_MAGIC;
    uint32_t version = S2PI_VERSION_V2;
    uint32_t num_rows = 2;
    double min_lat = -10.0, max_lat = 10.0, min_lng = -20.0, max_lng = 20.0;

    memcpy(ptr, &magic, 4);
    ptr += 4;
    memcpy(ptr, &version, 4);
    ptr += 4;
    memcpy(ptr, &num_rows, 4);
    ptr += 4;
    memcpy(ptr, &num_indexed, 4);
    ptr += 4;
    memcpy(ptr, &min_lat, 8);
    ptr += 8;
    memcpy(ptr, &max_lat, 8);
    ptr += 8;
    memcpy(ptr, &min_lng, 8);
    ptr += 8;
    memcpy(ptr, &max_lng, 8);
    ptr += 8;

    // Write AoS entries
    memcpy(ptr, &cell_id_a, 8);
    memcpy(ptr + 8, &row_id_a, 4);
    ptr += 12;
    memcpy(ptr, &cell_id_b, 8);
    memcpy(ptr + 8, &row_id_b, 4);
    ptr += 12;

    uint32_t checksum = crc32c::Value(buf.data(), data_size);
    memcpy(buf.data() + data_size, &checksum, sizeof(checksum));

    std::ofstream out(file_path, std::ios::binary);
    out.write(buf.data(), buf.size());
    out.close();

    // Verify the reader can open and query a v2 file
    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));
    ASSERT_EQ(reader->num_rows(), 2);
    ASSERT_EQ(reader->num_indexed(), 2);
    ASSERT_TRUE(reader->bbox_overlaps(-5.0, 5.0, -15.0, 15.0));

    // Query with a cell range that covers both fabricated cell_ids
    std::vector<uint64_t> covering = {cell_id_a, cell_id_b};
    std::vector<uint32_t> row_ids;
    ASSERT_OK(reader->query(covering, &row_ids));
    ASSERT_EQ(row_ids.size(), 2);
}

TEST_F(S2PointIndexTest, QueryBitsetCorrectness) {
    std::string file_path = (_test_dir / "test_bitset.s2pi").string();

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    const int num_points = 100;
    for (int i = 0; i < num_points; i++) {
        double lng = 0.001 * i;
        double lat = 0.001 * i;
        std::string encoded = encode_point(lng, lat);
        Slice slice(encoded);
        writer->add_values(&slice, 1);
    }

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));

    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));

    auto covering_opt = S2IndexFilter::compute_covering(
            "POLYGON ((-0.001 -0.001, 0.05 -0.001, 0.05 0.05, -0.001 0.05, -0.001 -0.001))");
    ASSERT_TRUE(covering_opt.has_value());
    auto& covering = *covering_opt;

    // Get results via query()
    std::vector<uint32_t> row_ids;
    ASSERT_OK(reader->query(covering, &row_ids));

    // Get results via query_bitset()
    uint32_t num_rows = reader->num_rows();
    size_t num_words = (static_cast<size_t>(num_rows) + 63) / 64;
    std::vector<uint64_t> bitset(num_words, 0);
    uint32_t matched_count = 0;
    ASSERT_OK(reader->query_bitset(covering, bitset.data(), num_rows, &matched_count));

    // Extract row_ids from bitset
    std::vector<uint32_t> bitset_row_ids;
    for (size_t w = 0; w < num_words; w++) {
        uint64_t word = bitset[w];
        while (word != 0) {
            int bit = __builtin_ctzll(word);
            bitset_row_ids.push_back(static_cast<uint32_t>(w * 64) + bit);
            word &= word - 1;
        }
    }

    // query_bitset deduplicates and produces sorted results inherently
    std::sort(row_ids.begin(), row_ids.end());
    row_ids.erase(std::unique(row_ids.begin(), row_ids.end()), row_ids.end());

    ASSERT_EQ(row_ids.size(), bitset_row_ids.size());
    ASSERT_EQ(matched_count, bitset_row_ids.size());
    for (size_t i = 0; i < row_ids.size(); i++) {
        ASSERT_EQ(row_ids[i], bitset_row_ids[i]) << "Mismatch at index " << i;
    }
}

TEST_F(S2PointIndexTest, LargeIndexQueryBenchmark) {
    std::string file_path = (_test_dir / "test_large.s2pi").string();

    constexpr int NUM_POINTS = 100000;

    auto writer = std::make_unique<S2PointIndexWriter>(nullptr, file_path);
    ASSERT_OK(writer->init());

    for (int i = 0; i < NUM_POINTS; i++) {
        double lng = -180.0 + 360.0 * (i % 1000) / 1000.0;
        double lat = -90.0 + 180.0 * (i / 1000) / 100.0;
        std::string encoded = encode_point(lng, lat);
        Slice slice(encoded);
        writer->add_values(&slice, 1);
    }

    uint64_t index_size = 0;
    ASSERT_OK(writer->finish(&index_size));

    auto reader = std::make_unique<S2PointIndexReader>();
    ASSERT_OK(reader->open(file_path));
    ASSERT_EQ(reader->num_indexed(), NUM_POINTS);

    auto covering_opt =
            S2IndexFilter::compute_covering("POLYGON ((-10 -10, 10 -10, 10 10, -10 10, -10 -10))");
    ASSERT_TRUE(covering_opt.has_value());
    auto& covering = *covering_opt;

    // Benchmark query()
    {
        auto start = std::chrono::high_resolution_clock::now();
        constexpr int ITERS = 100;
        for (int iter = 0; iter < ITERS; iter++) {
            std::vector<uint32_t> row_ids;
            ASSERT_OK(reader->query(covering, &row_ids));
        }
        auto end = std::chrono::high_resolution_clock::now();
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
        LOG(INFO) << "query() " << NUM_POINTS << " entries, " << covering.size() << " cells: " << us / ITERS
                  << " us/iter (" << ITERS << " iters)";
    }

    // Benchmark query_bitset()
    {
        uint32_t num_rows = reader->num_rows();
        size_t num_words = (static_cast<size_t>(num_rows) + 63) / 64;
        auto start = std::chrono::high_resolution_clock::now();
        constexpr int ITERS = 100;
        for (int iter = 0; iter < ITERS; iter++) {
            std::vector<uint64_t> bitset(num_words, 0);
            uint32_t matched = 0;
            ASSERT_OK(reader->query_bitset(covering, bitset.data(), num_rows, &matched));
        }
        auto end = std::chrono::high_resolution_clock::now();
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
        LOG(INFO) << "query_bitset() " << NUM_POINTS << " entries, " << covering.size() << " cells: " << us / ITERS
                  << " us/iter (" << ITERS << " iters)";
    }
}

} // namespace starrocks
