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
#include <optional>
#include <string>
#include <vector>

#include "storage/index/s2/s2_index_filter.h"

namespace starrocks {

struct SpatialSearchOption {
    bool enable_use_s2_index = false;
    std::string query_shape_wkt;
    std::string spatial_predicate;
    int32_t spatial_column_id = -1;
    int32_t s2_max_cells = 30;
    int32_t s2_max_level = 20;

    // Cached covering and bbox, computed lazily and shared across segments.
    // Both are computed from a single WKT parse via compute_covering_and_bbox().
    mutable std::once_flag compute_once;
    mutable std::optional<std::vector<uint64_t>> cached_covering;
    mutable std::optional<GeoBBox> cached_bbox;

    void ensure_covering() const { _ensure_computed(); }

    void ensure_bbox() const { _ensure_computed(); }

private:
    void _ensure_computed() const {
        std::call_once(compute_once, [this]() {
            auto result = S2IndexFilter::compute_covering_and_bbox(query_shape_wkt, s2_max_cells, s2_max_level);
            if (result.has_value()) {
                cached_covering = std::move(result->covering);
                cached_bbox = result->bbox;
            }
        });
    }
};

using SpatialSearchOptionPtr = std::shared_ptr<SpatialSearchOption>;

} // namespace starrocks
