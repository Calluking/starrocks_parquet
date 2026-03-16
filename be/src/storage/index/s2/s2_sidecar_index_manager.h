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

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "common/status.h"
#include "storage/index/s2/s2_point_index_core.h"
#include "storage/index/s2/s2_point_index_reader.h"

namespace starrocks {

// Manages a BE-local cache of .s2pi sidecar files for external data files.
//
// Lifecycle:
// 1. Scanner calls get_cached() at open() time. On hit, uses the reader.
// 2. On miss, scanner reads geometry column during normal scan, decodes WKB
//    points into S2CellIds, and calls build_and_cache() with the SoA data.
// 3. Subsequent queries on the same file hit the cache.
//
// Cache key: (data_file_path, file_length).
// Cache path: {cache_dir}/{fnv_hash}.s2pi
class S2SidecarIndexManager {
public:
    static S2SidecarIndexManager* instance();

    // Try to get a cached reader. Returns nullptr on miss.
    std::shared_ptr<S2PointIndexReader> get_cached(const std::string& data_file_path, int64_t file_length);

    // Build a .s2pi sidecar from pre-computed SoA data and cache the reader.
    // Called by the scanner after it has accumulated all (cell_id, row_id)
    // entries from the geometry column.
    StatusOr<std::shared_ptr<S2PointIndexReader>> build_and_cache(const std::string& data_file_path,
                                                                   int64_t file_length, uint32_t num_rows,
                                                                   const S2IndexSoA& soa, double min_lat,
                                                                   double max_lat, double min_lng, double max_lng);

    std::string cache_dir() const;
    size_t cache_entry_count() const;
    void clear_cache_for_test();

private:
    S2SidecarIndexManager() = default;

    std::string _make_cache_key(const std::string& data_file_path, int64_t file_length) const;
    std::string _make_cache_path(const std::string& cache_key) const;

    Status _write_sidecar(const std::string& path, uint32_t num_rows, const S2IndexSoA& soa, double min_lat,
                          double max_lat, double min_lng, double max_lng);

    mutable std::mutex _mu;
    std::unordered_map<std::string, std::shared_ptr<S2PointIndexReader>> _cache;
};

} // namespace starrocks
