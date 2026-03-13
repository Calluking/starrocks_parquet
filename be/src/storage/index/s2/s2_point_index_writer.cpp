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

#include "storage/index/s2/s2_point_index_writer.h"

#include <cmath>
#include <cstring>
#include <limits>

#include "base/hash/crc32c.h"
#include "base/string/slice.h"
#include "fs/fs.h"
#include "storage/index/s2/s2_point_index_core.h"
#include "storage/tablet_schema.h"

namespace starrocks {

struct S2PointIndexWriter::Impl {
    std::shared_ptr<TabletIndex> tablet_index;
    std::string file_path;
    S2PointIndexData* s2_index = nullptr;
    uint32_t current_row_id = 0;
    uint32_t num_indexed = 0;
    double min_lat = std::numeric_limits<double>::max();
    double max_lat = std::numeric_limits<double>::lowest();
    double min_lng = std::numeric_limits<double>::max();
    double max_lng = std::numeric_limits<double>::lowest();
};

S2PointIndexWriter::S2PointIndexWriter(std::shared_ptr<TabletIndex> tablet_index, std::string file_path)
        : _impl(std::make_unique<Impl>()) {
    _impl->tablet_index = std::move(tablet_index);
    _impl->file_path = std::move(file_path);
    _impl->s2_index = s2_index_create();
}

S2PointIndexWriter::~S2PointIndexWriter() {
    if (_impl && _impl->s2_index) {
        s2_index_destroy(_impl->s2_index);
    }
}

// No-op: initialization happens in the constructor. Required by the writer interface.
Status S2PointIndexWriter::init() {
    return Status::OK();
}

void S2PointIndexWriter::add_values(const void* values, size_t count) {
    auto* slices = reinterpret_cast<const Slice*>(values);
    for (size_t i = 0; i < count; i++) {
        const Slice& slice = slices[i];
        double lat, lng;
        if (s2_index_add_geo_point(_impl->s2_index, slice.data, slice.size, _impl->current_row_id, &lat, &lng)) {
            _impl->num_indexed++;
            _impl->min_lat = std::min(_impl->min_lat, lat);
            _impl->max_lat = std::max(_impl->max_lat, lat);
            _impl->min_lng = std::min(_impl->min_lng, lng);
            _impl->max_lng = std::max(_impl->max_lng, lng);
        }
        _impl->current_row_id++;
    }
}

void S2PointIndexWriter::add_nulls(uint32_t count) {
    _impl->current_row_id += count;
}

Status S2PointIndexWriter::finish(uint64_t* index_size) {
    constexpr size_t HEADER_SIZE = 48;
    constexpr size_t FOOTER_SIZE = 4;

    uint32_t magic = MAGIC;
    uint32_t version = VERSION;
    uint32_t num_rows = _impl->current_row_id;
    uint32_t num_indexed = _impl->num_indexed;
    double min_lat = _impl->num_indexed > 0 ? _impl->min_lat : 0.0;
    double max_lat = _impl->num_indexed > 0 ? _impl->max_lat : 0.0;
    double min_lng = _impl->num_indexed > 0 ? _impl->min_lng : 0.0;
    double max_lng = _impl->num_indexed > 0 ? _impl->max_lng : 0.0;

    auto soa = s2_index_get_entries_soa(_impl->s2_index);

    // v3 SoA layout: header | cell_ids[] | row_ids[] | checksum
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

    // Single file write via StarRocks FileSystem API (supports local and cloud storage)
    ASSIGN_OR_RETURN(auto fs, FileSystem::CreateSharedFromString(_impl->file_path));
    WritableFileOptions wopts{.sync_on_close = true, .mode = FileSystem::CREATE_OR_OPEN_WITH_TRUNCATE};
    ASSIGN_OR_RETURN(auto wf, fs->new_writable_file(wopts, _impl->file_path));
    RETURN_IF_ERROR(wf->append(Slice(buf.data(), buf.size())));
    RETURN_IF_ERROR(wf->close());

    if (index_size != nullptr) {
        *index_size = total_size;
    }
    return Status::OK();
}

uint64_t S2PointIndexWriter::size() const {
    // header(48) + entries(12 * num_indexed) + footer(4)
    return 48 + 12 * static_cast<uint64_t>(_impl->num_indexed) + 4;
}

} // namespace starrocks
