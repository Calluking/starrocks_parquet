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
#include <string>

#include "common/status.h"
#include "storage/index/s2/s2_point_index_core.h"

namespace starrocks {

class TabletIndex;

class S2PointIndexWriter {
public:
    static constexpr uint32_t MAGIC = S2PI_MAGIC;
    static constexpr uint32_t VERSION = S2PI_VERSION_V3;

    S2PointIndexWriter(std::shared_ptr<TabletIndex> tablet_index, std::string file_path);
    ~S2PointIndexWriter();

    Status init();
    void add_values(const void* values, size_t count);
    void add_nulls(uint32_t count);
    Status finish(uint64_t* index_size);
    uint64_t size() const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace starrocks
