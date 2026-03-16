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

#include <s2/s2cap.h>
#include <s2/s2cell_id.h>
#include <s2/s2earth.h>
#include <s2/s2latlng.h>
#include <s2/s2latlng_rect.h>
#include <s2/s2polygon.h>
#include <s2/s2region_coverer.h>

#include <charconv>
#include <cstdlib>
#include <cstring>

#include "geo/geo_types.h"
#include "storage/index/s2/s2_index_filter.h"

namespace starrocks {

namespace {
// Try to parse a CIRCLE WKT string of the form "CIRCLE ((<lng> <lat>), <radius>)".
// Returns a GeoCircle on success, nullptr on failure.
std::unique_ptr<GeoCircle> parse_circle_wkt(const std::string& wkt) {
    // Check prefix (case-insensitive)
    if (wkt.size() < 8) {
        return nullptr;
    }
    std::string prefix = wkt.substr(0, 6);
    for (auto& c : prefix) c = toupper(c);
    if (prefix != "CIRCLE") {
        return nullptr;
    }

    // Find the double-open-paren and closing structure: "CIRCLE ((<lng> <lat>), <radius>)"
    auto open_paren1 = wkt.find('(');
    if (open_paren1 == std::string::npos) return nullptr;
    auto open_paren2 = wkt.find('(', open_paren1 + 1);
    if (open_paren2 == std::string::npos) return nullptr;
    auto close_paren1 = wkt.find(')', open_paren2 + 1);
    if (close_paren1 == std::string::npos) return nullptr;

    // Extract "<lng> <lat>" between the inner parens
    std::string coords_str = wkt.substr(open_paren2 + 1, close_paren1 - open_paren2 - 1);

    // Find the comma after the inner closing paren, then extract radius
    auto comma = wkt.find(',', close_paren1 + 1);
    if (comma == std::string::npos) return nullptr;
    auto close_paren2 = wkt.find(')', comma + 1);
    if (close_paren2 == std::string::npos) return nullptr;

    std::string radius_str = wkt.substr(comma + 1, close_paren2 - comma - 1);

    // Parse lng and lat from coords_str (locale-independent)
    const char* p = coords_str.c_str();
    const char* p_end = p + coords_str.size();
    // Skip leading whitespace
    while (p < p_end && *p == ' ') p++;
    double lng;
    auto [ptr1, ec1] = std::from_chars(p, p_end, lng);
    if (ec1 != std::errc{} || ptr1 == p) return nullptr;
    // Skip whitespace between lng and lat
    p = ptr1;
    while (p < p_end && *p == ' ') p++;
    double lat;
    auto [ptr2, ec2] = std::from_chars(p, p_end, lat);
    if (ec2 != std::errc{} || ptr2 == p) return nullptr;
    // Allow trailing whitespace only
    p = ptr2;
    while (p < p_end && *p == ' ') p++;
    if (p != p_end) return nullptr;

    // Parse radius (locale-independent)
    const char* r = radius_str.c_str();
    const char* r_end = r + radius_str.size();
    while (r < r_end && *r == ' ') r++;
    double radius;
    auto [ptr3, ec3] = std::from_chars(r, r_end, radius);
    if (ec3 != std::errc{}) return nullptr;
    p = ptr3;
    while (p < r_end && *p == ' ') p++;
    if (p != r_end) return nullptr;

    auto circle = std::make_unique<GeoCircle>();
    if (circle->init(lng, lat, radius) != GEO_PARSE_OK) {
        return nullptr;
    }
    return circle;
}

// Parse a query shape from WKT. Supports standard WKT (polygon, etc.) and CIRCLE WKT.
std::unique_ptr<GeoShape> parse_query_shape(const std::string& wkt) {
    // Try standard WKT first
    GeoParseStatus status;
    std::unique_ptr<GeoShape> shape(GeoShape::from_wkt(wkt.c_str(), wkt.size(), &status));
    if (shape != nullptr) {
        return shape;
    }

    // Try CIRCLE format
    auto circle = parse_circle_wkt(wkt);
    if (circle != nullptr) {
        return circle;
    }

    return nullptr;
}

// Get an S2Region and S2LatLngRect from a parsed shape for covering/bbox computation.
// For polygons: uses S2Polygon directly.
// For circles: uses S2Cap directly.
// Returns false if the shape type is not supported.
struct ShapeRegionInfo {
    const S2Region* region;
    S2LatLngRect rect_bound;
};

bool get_region_info(const GeoShape* shape, ShapeRegionInfo* info) {
    if (shape->type() == GEO_SHAPE_POLYGON) {
        auto* geo_polygon = static_cast<const GeoPolygon*>(shape);
        const S2Polygon* polygon = geo_polygon->polygon();
        if (polygon == nullptr) return false;
        info->region = polygon;
        info->rect_bound = polygon->GetRectBound();
        return true;
    }
    if (shape->type() == GEO_SHAPE_CIRCLE) {
        auto* geo_circle = static_cast<const GeoCircle*>(shape);
        const S2Cap* cap = geo_circle->cap();
        if (cap == nullptr) return false;
        info->region = cap;
        info->rect_bound = cap->GetRectBound();
        return true;
    }
    return false;
}

} // namespace

std::optional<std::vector<uint64_t>> S2IndexFilter::compute_covering(const std::string& wkt, int max_cells,
                                                                      int max_level) {
    auto shape = parse_query_shape(wkt);
    if (shape == nullptr) {
        return std::nullopt;
    }

    ShapeRegionInfo info;
    if (!get_region_info(shape.get(), &info)) {
        return std::nullopt;
    }

    S2RegionCoverer coverer;
    coverer.mutable_options()->set_max_cells(max_cells);
    coverer.mutable_options()->set_max_level(max_level);

    std::vector<S2CellId> covering;
    coverer.GetCovering(*info.region, &covering);

    std::vector<uint64_t> result;
    result.reserve(covering.size());
    for (const auto& cell : covering) {
        result.push_back(cell.id());
    }
    return result;
}

std::optional<GeoBBox> S2IndexFilter::compute_bbox(const std::string& wkt) {
    auto shape = parse_query_shape(wkt);
    if (shape == nullptr) {
        return std::nullopt;
    }

    ShapeRegionInfo info;
    if (!get_region_info(shape.get(), &info)) {
        return std::nullopt;
    }

    return GeoBBox{
            .min_lat = info.rect_bound.lat_lo().degrees(),
            .max_lat = info.rect_bound.lat_hi().degrees(),
            .min_lng = info.rect_bound.lng_lo().degrees(),
            .max_lng = info.rect_bound.lng_hi().degrees(),
    };
}

std::optional<S2CoveringAndBBox> S2IndexFilter::compute_covering_and_bbox(const std::string& wkt, int max_cells,
                                                                          int max_level) {
    auto shape = parse_query_shape(wkt);
    if (shape == nullptr) {
        return std::nullopt;
    }

    ShapeRegionInfo info;
    if (!get_region_info(shape.get(), &info)) {
        return std::nullopt;
    }

    S2RegionCoverer coverer;
    coverer.mutable_options()->set_max_cells(max_cells);
    coverer.mutable_options()->set_max_level(max_level);

    std::vector<S2CellId> covering;
    coverer.GetCovering(*info.region, &covering);

    std::vector<uint64_t> cell_ids;
    cell_ids.reserve(covering.size());
    for (const auto& cell : covering) {
        cell_ids.push_back(cell.id());
    }

    GeoBBox bbox{
            .min_lat = info.rect_bound.lat_lo().degrees(),
            .max_lat = info.rect_bound.lat_hi().degrees(),
            .min_lng = info.rect_bound.lng_lo().degrees(),
            .max_lng = info.rect_bound.lng_hi().degrees(),
    };

    return S2CoveringAndBBox{std::move(cell_ids), bbox};
}

bool S2IndexFilter::point_in_covering(double lat_deg, double lng_deg,
                                       const std::vector<uint64_t>& covering_cell_ids) {
    S2CellId point_cell(S2LatLng::FromDegrees(lat_deg, lng_deg));
    for (uint64_t cell_id : covering_cell_ids) {
        S2CellId covering_cell(cell_id);
        if (covering_cell.contains(point_cell)) {
            return true;
        }
    }
    return false;
}

uint64_t S2IndexFilter::point_cell_id(double lat_deg, double lng_deg) {
    return S2CellId(S2LatLng::FromDegrees(lat_deg, lng_deg)).id();
}

} // namespace starrocks
