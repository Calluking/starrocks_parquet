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
#include <memory>
#include <string>
#include <vector>

#include "common/status.h"

namespace starrocks {

class S2PointIndexReader {
public:
    S2PointIndexReader();
    ~S2PointIndexReader();

    Status open(const std::string& file_path);

    // Query all points within the covering cells. Returns matching row IDs.
    // covering_cell_ids are uint64 representation of S2CellIds.
    Status query(const std::vector<uint64_t>& covering_cell_ids, std::vector<uint32_t>* row_ids) const;

    // Query into a caller-supplied bitset (one bit per row). Sets bit row_id
    // for each matching row. The bitset must have at least (num_rows+63)/64
    // uint64_t words, all zero-initialized by the caller. Returns the number
    // of bits set.
    Status query_bitset(const std::vector<uint64_t>& covering_cell_ids, uint64_t* bitset, uint32_t bitset_num_rows,
                        uint32_t* matched_count) const;

    bool bbox_overlaps(double qmin_lat, double qmax_lat, double qmin_lng, double qmax_lng) const;

    uint32_t num_rows() const;
    uint32_t num_indexed() const;
    bool is_open() const;
    size_t mem_usage() const;

    double min_lat() const;
    double max_lat() const;
    double min_lng() const;
    double max_lng() const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace starrocks
