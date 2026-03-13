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

#include "storage/index/s2/s2_point_index_reader.h"

#include <algorithm>
#include <cstring>

#ifdef __AVX2__
#include <immintrin.h>
#endif

#include "base/hash/crc32c.h"
#include "fs/fs.h"
#include "storage/index/s2/s2_point_index_core.h"

namespace starrocks {

struct S2PointIndexReader::Impl {
    std::vector<uint64_t> cell_ids;
    std::vector<uint32_t> row_ids;
    uint32_t num_rows = 0;
    uint32_t num_indexed = 0;
    double min_lat = 0;
    double max_lat = 0;
    double min_lng = 0;
    double max_lng = 0;
    bool opened = false;
};

S2PointIndexReader::S2PointIndexReader() : _impl(std::make_unique<Impl>()) {}

S2PointIndexReader::~S2PointIndexReader() = default;

Status S2PointIndexReader::open(const std::string& file_path) {
    ASSIGN_OR_RETURN(auto fs, FileSystem::CreateSharedFromString(file_path));
    ASSIGN_OR_RETURN(auto read_file, fs->new_random_access_file(file_path));
    ASSIGN_OR_RETURN(auto file_size, read_file->get_size());

    constexpr size_t HEADER_SIZE = 48;
    constexpr size_t FOOTER_SIZE = 4;

    if (file_size <= 0) {
        return Status::Corruption("S2 point index file has invalid size: " + file_path);
    }

    if (file_size < static_cast<int64_t>(HEADER_SIZE + FOOTER_SIZE)) {
        return Status::Corruption("S2 point index file too small: " + file_path);
    }

    // Read header
    char header_buf[HEADER_SIZE];
    RETURN_IF_ERROR(read_file->read_at_fully(0, header_buf, HEADER_SIZE));

    const char* ptr = header_buf;
    uint32_t magic;
    memcpy(&magic, ptr, sizeof(magic));
    ptr += sizeof(magic);
    if (magic != S2PI_MAGIC) {
        return Status::Corruption("Invalid S2 point index file magic: " + file_path);
    }

    uint32_t version;
    memcpy(&version, ptr, sizeof(version));
    ptr += sizeof(version);
    if (version != S2PI_VERSION_V2 && version != S2PI_VERSION_V3) {
        return Status::Corruption("Unsupported S2 point index version: " + std::to_string(version));
    }

    uint32_t num_rows, num_indexed;
    double min_lat, max_lat, min_lng, max_lng;
    memcpy(&num_rows, ptr, sizeof(num_rows));
    ptr += sizeof(num_rows);
    memcpy(&num_indexed, ptr, sizeof(num_indexed));
    ptr += sizeof(num_indexed);
    memcpy(&min_lat, ptr, sizeof(min_lat));
    ptr += sizeof(min_lat);
    memcpy(&max_lat, ptr, sizeof(max_lat));
    ptr += sizeof(max_lat);
    memcpy(&min_lng, ptr, sizeof(min_lng));
    ptr += sizeof(min_lng);
    memcpy(&max_lng, ptr, sizeof(max_lng));
    ptr += sizeof(max_lng);

    if (num_indexed > (1u << 28)) {
        return Status::Corruption("S2 point index num_indexed too large: " + std::to_string(num_indexed));
    }

    size_t expected_size = HEADER_SIZE + 12ULL * num_indexed + FOOTER_SIZE;
    if (static_cast<size_t>(file_size) != expected_size) {
        return Status::Corruption("S2 point index file size mismatch, expected " + std::to_string(expected_size) +
                                  " got " + std::to_string(file_size));
    }

    _impl->cell_ids.resize(num_indexed);
    _impl->row_ids.resize(num_indexed);

    if (version == S2PI_VERSION_V3 && num_indexed > 0) {
        // v3 SoA: read cell_ids and row_ids directly into their vectors,
        // avoiding an intermediate full-file buffer copy.
        size_t cell_bytes = sizeof(uint64_t) * num_indexed;
        size_t row_bytes = sizeof(uint32_t) * num_indexed;
        RETURN_IF_ERROR(read_file->read_at_fully(HEADER_SIZE, _impl->cell_ids.data(), cell_bytes));
        RETURN_IF_ERROR(read_file->read_at_fully(HEADER_SIZE + cell_bytes, _impl->row_ids.data(), row_bytes));

        // Validate CRC32C: extend incrementally over header, cell_ids, row_ids
        uint32_t crc = crc32c::Value(header_buf, HEADER_SIZE);
        crc = crc32c::Extend(crc, reinterpret_cast<const char*>(_impl->cell_ids.data()), cell_bytes);
        crc = crc32c::Extend(crc, reinterpret_cast<const char*>(_impl->row_ids.data()), row_bytes);

        uint32_t stored_checksum;
        RETURN_IF_ERROR(read_file->read_at_fully(HEADER_SIZE + cell_bytes + row_bytes, &stored_checksum,
                                                 sizeof(stored_checksum)));
        if (stored_checksum != crc) {
            return Status::Corruption("S2 point index file checksum mismatch: " + file_path);
        }
    } else {
        // v2 (or empty v3): read entire file for AoS->SoA conversion
        std::string buf(static_cast<size_t>(file_size), '\0');
        memcpy(buf.data(), header_buf, HEADER_SIZE);
        if (file_size > static_cast<int64_t>(HEADER_SIZE)) {
            RETURN_IF_ERROR(read_file->read_at_fully(HEADER_SIZE, buf.data() + HEADER_SIZE, file_size - HEADER_SIZE));
        }

        size_t data_size = static_cast<size_t>(file_size) - FOOTER_SIZE;
        uint32_t stored_checksum;
        memcpy(&stored_checksum, buf.data() + data_size, sizeof(stored_checksum));
        uint32_t computed_checksum = crc32c::Value(buf.data(), data_size);
        if (stored_checksum != computed_checksum) {
            return Status::Corruption("S2 point index file checksum mismatch: " + file_path);
        }

        if (num_indexed > 0) {
            const char* entry_ptr = buf.data() + HEADER_SIZE;
            for (uint32_t i = 0; i < num_indexed; i++) {
                memcpy(&_impl->cell_ids[i], entry_ptr, sizeof(uint64_t));
                memcpy(&_impl->row_ids[i], entry_ptr + sizeof(uint64_t), sizeof(uint32_t));
                entry_ptr += 12;
            }
        }
    }

    _impl->num_rows = num_rows;
    _impl->num_indexed = num_indexed;
    _impl->min_lat = min_lat;
    _impl->max_lat = max_lat;
    _impl->min_lng = min_lng;
    _impl->max_lng = max_lng;
    _impl->opened = true;

    return Status::OK();
}

namespace {

struct CellRange {
    uint64_t range_min;
    uint64_t range_max;
    bool is_leaf; // leaf cells (S2 level 30) have range_min == range_max
};

std::vector<CellRange> build_sorted_ranges(const std::vector<uint64_t>& covering_cell_ids) {
    std::vector<CellRange> ranges;
    ranges.reserve(covering_cell_ids.size());
    for (uint64_t cell_id_val : covering_cell_ids) {
        if (cell_id_val == 0) {
            continue;
        }
        uint64_t lsb = cell_id_val & (~cell_id_val + 1);
        ranges.push_back({cell_id_val - (lsb - 1), cell_id_val + (lsb - 1), lsb == 1});
    }
    std::sort(ranges.begin(), ranges.end(), [](const CellRange& a, const CellRange& b) {
        return a.range_min < b.range_min;
    });
    return ranges;
}

// Binary search with prefetch hints. Prefetches the midpoint of each half
// of the remaining range to hide cache miss latency during the search.
size_t prefetch_lower_bound(const uint64_t* data, size_t begin, size_t end, uint64_t target) {
    size_t len = end - begin;
    while (len > 0) {
        size_t half = len >> 1;
        size_t mid = begin + half;
        // Prefetch both children of the next binary search step
        __builtin_prefetch(data + begin + (half >> 1), 0, 1);
        __builtin_prefetch(data + mid + 1 + (half >> 1), 0, 1);
        if (data[mid] < target) {
            begin = mid + 1;
            len -= half + 1;
        } else {
            len = half;
        }
    }
    return begin;
}

} // namespace

Status S2PointIndexReader::query(const std::vector<uint64_t>& covering_cell_ids,
                                 std::vector<uint32_t>* row_ids) const {
    if (!_impl->opened) {
        return Status::InternalError("S2 point index reader not opened");
    }

    row_ids->clear();

    const uint64_t* cell_data = _impl->cell_ids.data();
    const uint32_t* row_data = _impl->row_ids.data();
    const size_t n = _impl->cell_ids.size();

    auto ranges = build_sorted_ranges(covering_cell_ids);
    size_t search_start = 0;

    for (const auto& range : ranges) {
        size_t pos = prefetch_lower_bound(cell_data, search_start, n, range.range_min);

        if (range.is_leaf) {
            if (pos < n && cell_data[pos] == range.range_min) {
                row_ids->push_back(row_data[pos]);
                ++pos;
            }
        } else {
            while (pos < n && cell_data[pos] <= range.range_max) {
                row_ids->push_back(row_data[pos]);
                ++pos;
            }
        }
        search_start = pos;
    }

    return Status::OK();
}

Status S2PointIndexReader::query_bitset(const std::vector<uint64_t>& covering_cell_ids, uint64_t* bitset,
                                        uint32_t bitset_num_rows, uint32_t* matched_count) const {
    if (!_impl->opened) {
        return Status::InternalError("S2 point index reader not opened");
    }

    const uint64_t* cell_data = _impl->cell_ids.data();
    const uint32_t* row_data = _impl->row_ids.data();
    const size_t n = _impl->cell_ids.size();
    uint32_t count = 0;

    auto ranges = build_sorted_ranges(covering_cell_ids);
    size_t search_start = 0;

    for (const auto& range : ranges) {
        size_t pos = prefetch_lower_bound(cell_data, search_start, n, range.range_min);

        if (range.is_leaf) {
            // Leaf cell: at most one matching entry
            if (pos < n && cell_data[pos] == range.range_min) {
                uint32_t rid = row_data[pos];
                if (rid < bitset_num_rows) {
                    uint64_t mask = 1ULL << (rid & 63);
                    uint64_t& word = bitset[rid >> 6];
                    if (!(word & mask)) {
                        word |= mask;
                        count++;
                    }
                }
                ++pos;
            }
            search_start = pos;
            continue;
        }

#ifdef __AVX2__
        constexpr uint64_t SIGN_BIT = 0x8000000000000000ULL;
        __m256i v_sign_flip = _mm256_set1_epi64x(SIGN_BIT);
        __m256i v_range_max = _mm256_set1_epi64x(range.range_max ^ SIGN_BIT);

        while (pos + 4 <= n) {
            __m256i v_cells = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cell_data + pos));
            __m256i v_flipped = _mm256_xor_si256(v_cells, v_sign_flip);
            __m256i cmp = _mm256_cmpgt_epi64(v_flipped, v_range_max);
            int mask = _mm256_movemask_epi8(cmp);
            if (mask != 0) {
                break;
            }
            for (int i = 0; i < 4; i++) {
                uint32_t rid = row_data[pos + i];
                if (rid < bitset_num_rows) {
                    uint64_t bit_mask = 1ULL << (rid & 63);
                    uint64_t& word = bitset[rid >> 6];
                    if (!(word & bit_mask)) {
                        word |= bit_mask;
                        count++;
                    }
                }
            }
            pos += 4;
        }
#endif

        while (pos < n && cell_data[pos] <= range.range_max) {
            uint32_t rid = row_data[pos];
            if (rid < bitset_num_rows) {
                uint64_t mask = 1ULL << (rid & 63);
                uint64_t& word = bitset[rid >> 6];
                if (!(word & mask)) {
                    word |= mask;
                    count++;
                }
            }
            ++pos;
        }
        search_start = pos;
    }

    if (matched_count != nullptr) {
        *matched_count = count;
    }
    return Status::OK();
}

bool S2PointIndexReader::bbox_overlaps(double qmin_lat, double qmax_lat, double qmin_lng, double qmax_lng) const {
    if (!_impl->opened || _impl->num_indexed == 0) return false;
    return !(_impl->max_lat < qmin_lat || _impl->min_lat > qmax_lat || _impl->max_lng < qmin_lng ||
             _impl->min_lng > qmax_lng);
}

uint32_t S2PointIndexReader::num_rows() const {
    return _impl->num_rows;
}
uint32_t S2PointIndexReader::num_indexed() const {
    return _impl->num_indexed;
}
bool S2PointIndexReader::is_open() const {
    return _impl->opened;
}
size_t S2PointIndexReader::mem_usage() const {
    return sizeof(S2PointIndexReader) + sizeof(Impl) + _impl->cell_ids.capacity() * sizeof(uint64_t) +
           _impl->row_ids.capacity() * sizeof(uint32_t);
}
double S2PointIndexReader::min_lat() const {
    return _impl->min_lat;
}
double S2PointIndexReader::max_lat() const {
    return _impl->max_lat;
}
double S2PointIndexReader::min_lng() const {
    return _impl->min_lng;
}
double S2PointIndexReader::max_lng() const {
    return _impl->max_lng;
}

} // namespace starrocks
