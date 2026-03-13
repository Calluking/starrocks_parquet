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
#include <cstring>

namespace starrocks {

// WKB Point layout (ISO 13249):
//   byte_order  : 1 byte  (0x01 = little-endian, 0x00 = big-endian)
//   type        : 4 bytes (1 = Point)
//   x/longitude : 8 bytes (double)
//   y/latitude  : 8 bytes (double)
//   Total       : 21 bytes
//
// Returns true on success, writing *lng and *lat. Returns false if the data
// is too short, has an unrecognized byte order, or the type is not Point.

static constexpr size_t WKB_POINT_SIZE = 21;
static constexpr uint32_t WKB_TYPE_POINT_LE = 0x00000001;
static constexpr uint32_t WKB_TYPE_POINT_BE = 0x01000000;

inline bool decode_wkb_point(const char* data, size_t size, double* lng, double* lat) {
    if (size < WKB_POINT_SIZE) {
        return false;
    }

    uint8_t byte_order = static_cast<uint8_t>(data[0]);
    uint32_t wkb_type;
    std::memcpy(&wkb_type, data + 1, 4);

    double x, y;

    if (byte_order == 0x01) {
        // Little-endian
        if (wkb_type != WKB_TYPE_POINT_LE) {
            return false;
        }
        std::memcpy(&x, data + 5, 8);
        std::memcpy(&y, data + 13, 8);
    } else if (byte_order == 0x00) {
        // Big-endian: swap bytes for type, x, y
        if (wkb_type != WKB_TYPE_POINT_BE) {
            return false;
        }
        // Byte-swap doubles
        char buf[8];
        for (int i = 0; i < 8; i++) buf[i] = data[12 - i];
        std::memcpy(&x, buf, 8);
        for (int i = 0; i < 8; i++) buf[i] = data[20 - i];
        std::memcpy(&y, buf, 8);
    } else {
        return false;
    }

    *lng = x;
    *lat = y;
    return true;
}

} // namespace starrocks
