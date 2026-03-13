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

#include <cstddef>
#include <cstdint>
#include <vector>

namespace starrocks {

constexpr uint32_t S2PI_MAGIC = 0x53325049; // "S2PI"
constexpr uint32_t S2PI_VERSION_V2 = 2;
constexpr uint32_t S2PI_VERSION_V3 = 3;

struct S2PointIndexData;

S2PointIndexData* s2_index_create();
void s2_index_destroy(S2PointIndexData* idx);

// Decode a binary GeoPoint and add it to the index.
// On success sets *lat/*lng and returns true; on failure returns false.
bool s2_index_add_geo_point(S2PointIndexData* idx, const char* data, size_t size, uint32_t row_id, double* lat,
                            double* lng);

#pragma pack(push, 1)
struct S2IndexEntry {
    uint64_t cell_id;
    uint32_t row_id;

    bool operator<(const S2IndexEntry& other) const { return cell_id < other.cell_id; }
};
#pragma pack(pop)

static_assert(sizeof(S2IndexEntry) == 12, "S2IndexEntry must be 12 bytes for bulk I/O");

// SoA (Structure-of-Arrays) layout for better cache utilization during binary
// search. Separate cell_id[] and row_id[] arrays allow the search to only
// touch 8-byte cell_ids, fitting 8 per cache line instead of ~5 with AoS.
struct S2IndexSoA {
    std::vector<uint64_t> cell_ids;
    std::vector<uint32_t> row_ids;
};

std::vector<S2IndexEntry> s2_index_get_entries(const S2PointIndexData* idx);
S2IndexSoA s2_index_get_entries_soa(const S2PointIndexData* idx);

} // namespace starrocks
