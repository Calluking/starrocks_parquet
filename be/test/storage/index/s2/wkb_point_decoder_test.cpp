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

#include "storage/index/s2/wkb_point_decoder.h"

#include <cmath>
#include <cstring>

#include "gtest/gtest.h"

namespace starrocks {

class WkbPointDecoderTest : public ::testing::Test {};

static std::string make_wkb_point_le(double lng, double lat) {
    std::string buf(21, '\0');
    buf[0] = 0x01; // little-endian
    uint32_t type = 1; // Point
    std::memcpy(&buf[1], &type, 4);
    std::memcpy(&buf[5], &lng, 8);
    std::memcpy(&buf[13], &lat, 8);
    return buf;
}

static std::string make_wkb_point_be(double lng, double lat) {
    std::string buf(21, '\0');
    buf[0] = 0x00; // big-endian
    uint32_t type_be = 0x01000000; // 1 in big-endian
    std::memcpy(&buf[1], &type_be, 4);
    // Swap bytes for doubles
    char tmp[8];
    std::memcpy(tmp, &lng, 8);
    for (int i = 0; i < 8; i++) buf[5 + i] = tmp[7 - i];
    std::memcpy(tmp, &lat, 8);
    for (int i = 0; i < 8; i++) buf[13 + i] = tmp[7 - i];
    return buf;
}

TEST_F(WkbPointDecoderTest, LittleEndianDecode) {
    double lng_in = -73.985428, lat_in = 40.748817;
    auto wkb = make_wkb_point_le(lng_in, lat_in);

    double lng_out = 0, lat_out = 0;
    ASSERT_TRUE(decode_wkb_point(wkb.data(), wkb.size(), &lng_out, &lat_out));
    EXPECT_DOUBLE_EQ(lng_out, lng_in);
    EXPECT_DOUBLE_EQ(lat_out, lat_in);
}

TEST_F(WkbPointDecoderTest, BigEndianDecode) {
    double lng_in = 2.294694, lat_in = 48.858093;
    auto wkb = make_wkb_point_be(lng_in, lat_in);

    double lng_out = 0, lat_out = 0;
    ASSERT_TRUE(decode_wkb_point(wkb.data(), wkb.size(), &lng_out, &lat_out));
    EXPECT_NEAR(lng_out, lng_in, 1e-6);
    EXPECT_NEAR(lat_out, lat_in, 1e-6);
}

TEST_F(WkbPointDecoderTest, TooShortBuffer) {
    char buf[10] = {};
    double lng, lat;
    ASSERT_FALSE(decode_wkb_point(buf, 10, &lng, &lat));
}

TEST_F(WkbPointDecoderTest, InvalidByteOrder) {
    auto wkb = make_wkb_point_le(0, 0);
    wkb[0] = 0xFF;
    double lng, lat;
    ASSERT_FALSE(decode_wkb_point(wkb.data(), wkb.size(), &lng, &lat));
}

TEST_F(WkbPointDecoderTest, WrongGeometryType) {
    auto wkb = make_wkb_point_le(0, 0);
    uint32_t line_type = 2;
    std::memcpy(&wkb[1], &line_type, 4);
    double lng, lat;
    ASSERT_FALSE(decode_wkb_point(wkb.data(), wkb.size(), &lng, &lat));
}

TEST_F(WkbPointDecoderTest, ZeroPoint) {
    auto wkb = make_wkb_point_le(0.0, 0.0);
    double lng, lat;
    ASSERT_TRUE(decode_wkb_point(wkb.data(), wkb.size(), &lng, &lat));
    EXPECT_DOUBLE_EQ(lng, 0.0);
    EXPECT_DOUBLE_EQ(lat, 0.0);
}

TEST_F(WkbPointDecoderTest, NegativeCoordinates) {
    double lng_in = -122.4194, lat_in = -37.7749;
    auto wkb = make_wkb_point_le(lng_in, lat_in);
    double lng_out, lat_out;
    ASSERT_TRUE(decode_wkb_point(wkb.data(), wkb.size(), &lng_out, &lat_out));
    EXPECT_DOUBLE_EQ(lng_out, lng_in);
    EXPECT_DOUBLE_EQ(lat_out, lat_in);
}

} // namespace starrocks
