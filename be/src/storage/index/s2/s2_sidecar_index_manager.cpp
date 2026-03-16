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

#include <cstring>
#include <filesystem>

#include "base/hash/crc32c.h"
#include "common/config.h"
#include "fs/fs.h"
#include "storage/index/s2/s2_point_index_core.h"
#include "base/hash/hash_util.hpp"

namespace starrocks {

S2SidecarIndexManager* S2SidecarIndexManager::instance() {
    static S2SidecarIndexManager mgr;
    return &mgr;
}

std::string S2SidecarIndexManager::cache_dir() const {
    std::string dir = config::s2_sidecar_index_cache_dir;
    if (dir.empty()) {
        const char* home = getenv("STARROCKS_HOME");
        dir = std::string(home ? home : ".") + "/data/s2_index_cache";
    }
    return dir;
}

size_t S2SidecarIndexManager::cache_entry_count() const {
    std::lock_guard<std::mutex> lk(_mu);
    return _cache.size();
}

void S2SidecarIndexManager::clear_cache_for_test() {
    std::lock_guard<std::mutex> lk(_mu);
    _cache.clear();
}

std::string S2SidecarIndexManager::_make_cache_key(const std::string& data_file_path, int64_t file_length) const {
    return data_file_path + ":" + std::to_string(file_length);
}

std::string S2SidecarIndexManager::_make_cache_path(const std::string& cache_key) const {
    uint32_t hash = HashUtil::fnv_hash(cache_key.data(), cache_key.size(), 0);
    return cache_dir() + "/" + std::to_string(hash) + ".s2pi";
}

std::shared_ptr<S2PointIndexReader> S2SidecarIndexManager::get_cached(const std::string& data_file_path,
                                                                       int64_t file_length) {
    std::string key = _make_cache_key(data_file_path, file_length);

    // Check in-memory cache
    {
        std::lock_guard<std::mutex> lk(_mu);
        auto it = _cache.find(key);
        if (it != _cache.end()) {
            return it->second;
        }
    }

    // Try loading from disk
    if (!config::enable_iceberg_parquet_external_s2_sidecar_persist) {
        return nullptr;
    }

    std::string sidecar_path = _make_cache_path(key);
    auto reader = std::make_shared<S2PointIndexReader>();
    Status st = reader->open(sidecar_path);
    if (st.ok()) {
        std::lock_guard<std::mutex> lk(_mu);
        _cache[key] = reader;
        return reader;
    }

    return nullptr;
}

StatusOr<std::shared_ptr<S2PointIndexReader>> S2SidecarIndexManager::build_and_cache(
        const std::string& data_file_path, int64_t file_length, uint32_t num_rows, const S2IndexSoA& soa,
        double min_lat, double max_lat, double min_lng, double max_lng) {
    std::string key = _make_cache_key(data_file_path, file_length);
    auto reader = std::make_shared<S2PointIndexReader>();

    if (config::enable_iceberg_parquet_external_s2_sidecar_persist) {
        std::string sidecar_path = _make_cache_path(key);

        // Ensure cache directory exists
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(sidecar_path).parent_path(), ec);

        RETURN_IF_ERROR(_write_sidecar(sidecar_path, num_rows, soa, min_lat, max_lat, min_lng, max_lng));
        RETURN_IF_ERROR(reader->open(sidecar_path));
    } else {
        std::string cache_key = "mem://" + key;
        std::string sidecar_path = _make_cache_path(cache_key);
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(sidecar_path).parent_path(), ec);
        RETURN_IF_ERROR(_write_sidecar(sidecar_path, num_rows, soa, min_lat, max_lat, min_lng, max_lng));
        RETURN_IF_ERROR(reader->open(sidecar_path));
        std::filesystem::remove(sidecar_path, ec);
    }

    {
        std::lock_guard<std::mutex> lk(_mu);
        _cache[key] = reader;
    }

    return reader;
}

Status S2SidecarIndexManager::_write_sidecar(const std::string& path, uint32_t num_rows, const S2IndexSoA& soa,
                                              double min_lat, double max_lat, double min_lng, double max_lng) {
    constexpr size_t HEADER_SIZE = 48;
    constexpr size_t FOOTER_SIZE = 4;

    uint32_t magic = S2PI_MAGIC;
    uint32_t version = S2PI_VERSION_V3;
    uint32_t num_indexed = static_cast<uint32_t>(soa.cell_ids.size());

    size_t cell_ids_bytes = sizeof(uint64_t) * soa.cell_ids.size();
    size_t row_ids_bytes = sizeof(uint32_t) * soa.row_ids.size();
    size_t data_size = HEADER_SIZE + cell_ids_bytes + row_ids_bytes;
    size_t total_size = data_size + FOOTER_SIZE;
    std::string buf(total_size, '\0');
    char* ptr = buf.data();

    memcpy(ptr, &magic, sizeof(magic));
    ptr += sizeof(magic);
    memcpy(ptr, &version, sizeof(version));
    ptr += sizeof(version);
    memcpy(ptr, &num_rows, sizeof(num_rows));
    ptr += sizeof(num_rows);
    memcpy(ptr, &num_indexed, sizeof(num_indexed));
    ptr += sizeof(num_indexed);
    memcpy(ptr, &min_lat, sizeof(min_lat));
    ptr += sizeof(min_lat);
    memcpy(ptr, &max_lat, sizeof(max_lat));
    ptr += sizeof(max_lat);
    memcpy(ptr, &min_lng, sizeof(min_lng));
    ptr += sizeof(min_lng);
    memcpy(ptr, &max_lng, sizeof(max_lng));
    ptr += sizeof(max_lng);

    if (!soa.cell_ids.empty()) {
        memcpy(ptr, soa.cell_ids.data(), cell_ids_bytes);
        ptr += cell_ids_bytes;
        memcpy(ptr, soa.row_ids.data(), row_ids_bytes);
        ptr += row_ids_bytes;
    }

    uint32_t checksum = crc32c::Value(buf.data(), data_size);
    memcpy(buf.data() + data_size, &checksum, sizeof(checksum));

    auto fs = FileSystem::Default();
    WritableFileOptions wopts{.sync_on_close = true, .mode = FileSystem::CREATE_OR_OPEN_WITH_TRUNCATE};
    ASSIGN_OR_RETURN(auto wf, fs->new_writable_file(wopts, path));
    RETURN_IF_ERROR(wf->append(Slice(buf.data(), buf.size())));
    RETURN_IF_ERROR(wf->close());

    return Status::OK();
}

} // namespace starrocks
