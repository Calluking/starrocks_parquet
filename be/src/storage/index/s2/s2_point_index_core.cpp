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

#include <s2/s2cell_id.h>
#include <s2/s2latlng.h>
#include <s2/s2point_index.h>

#include "geo/geo_types.h"
#include "storage/index/s2/s2_point_index_core.h"

namespace starrocks {

struct S2PointIndexData {
    S2PointIndex<uint32_t> index;
};

S2PointIndexData* s2_index_create() {
    return new S2PointIndexData();
}

void s2_index_destroy(S2PointIndexData* idx) {
    delete idx;
}

bool s2_index_add_geo_point(S2PointIndexData* idx, const char* data, size_t size, uint32_t row_id, double* lat,
                            double* lng) {
    GeoPoint point;
    if (!point.decode_from(data, size)) {
        return false;
    }
    const S2Point* s2p = point.point();
    if (s2p == nullptr) {
        return false;
    }
    idx->index.Add(*s2p, row_id);
    S2LatLng ll(*s2p);
    *lat = ll.lat().degrees();
    *lng = ll.lng().degrees();
    return true;
}

std::vector<S2IndexEntry> s2_index_get_entries(const S2PointIndexData* idx) {
    std::vector<S2IndexEntry> entries;
    S2PointIndex<uint32_t>::Iterator it(&idx->index);
    it.Begin();
    while (!it.done()) {
        entries.push_back({it.id().id(), it.data()});
        it.Next();
    }
    return entries;
}

S2IndexSoA s2_index_get_entries_soa(const S2PointIndexData* idx) {
    S2IndexSoA soa;
    S2PointIndex<uint32_t>::Iterator it(&idx->index);
    it.Begin();
    while (!it.done()) {
        soa.cell_ids.push_back(it.id().id());
        soa.row_ids.push_back(it.data());
        it.Next();
    }
    return soa;
}

} // namespace starrocks
