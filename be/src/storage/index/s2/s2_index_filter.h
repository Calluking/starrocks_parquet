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
#include <optional>
#include <string>
#include <vector>

namespace starrocks {

struct GeoBBox {
    double min_lat;
    double max_lat;
    double min_lng;
    double max_lng;
};

struct S2CoveringAndBBox {
    std::vector<uint64_t> covering;
    GeoBBox bbox;
};

class S2IndexFilter {
public:
    // Compute covering cell IDs for a WKT query shape (polygon/circle).
    // Returns cell IDs as uint64_t values, or nullopt on parse failure.
    static std::optional<std::vector<uint64_t>> compute_covering(const std::string& wkt, int max_cells = 30,
                                                                  int max_level = 20);

    // Compute bounding box for a WKT query shape.
    static std::optional<GeoBBox> compute_bbox(const std::string& wkt);

    // Parse WKT once and compute both covering and bounding box.
    static std::optional<S2CoveringAndBBox> compute_covering_and_bbox(const std::string& wkt, int max_cells = 30,
                                                                      int max_level = 20);

    // Check if a point (lat/lng degrees) falls within any of the covering cells.
    // The covering_cell_ids must be sorted.
    static bool point_in_covering(double lat_deg, double lng_deg, const std::vector<uint64_t>& covering_cell_ids);

    // Convert a point in degrees to the corresponding S2 cell id.
    static uint64_t point_cell_id(double lat_deg, double lng_deg);
};

} // namespace starrocks
