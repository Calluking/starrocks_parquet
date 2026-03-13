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

package com.starrocks.planner;

import com.starrocks.common.Config;
import com.starrocks.common.FeConstants;
import com.starrocks.qe.ConnectContext;
import com.starrocks.sql.plan.PlanTestBase;
import org.junit.jupiter.api.BeforeAll;
import org.junit.jupiter.api.Test;

public class S2IndexTest extends PlanTestBase {

    @BeforeAll
    public static void beforeClass() throws Exception {
        PlanTestBase.beforeClass();
        Config.enable_experimental_s2_index = true;
        FeConstants.enablePruneEmptyOutputScan = false;
        starRocksAssert.withTable("CREATE TABLE test.test_s2_geo ("
                + " id INT,"
                + " location VARCHAR(65533),"
                + " INDEX idx_s2 (location) USING S2"
                + ") "
                + "DUPLICATE KEY(id) "
                + "DISTRIBUTED BY HASH(id) BUCKETS 1 "
                + "PROPERTIES ('replication_num'='1');");
        starRocksAssert.withTable("CREATE TABLE test.test_s2_geo_varbinary ("
                + " id INT,"
                + " location VARBINARY,"
                + " INDEX idx_s2 (location) USING S2"
                + ") "
                + "DUPLICATE KEY(id) "
                + "DISTRIBUTED BY HASH(id) BUCKETS 1 "
                + "PROPERTIES ('replication_num'='1');");
        starRocksAssert.withTable("CREATE TABLE test.test_s2_geo_varchar255 ("
                + " id INT,"
                + " location VARCHAR(255),"
                + " INDEX idx_s2 (location) USING S2"
                + ") "
                + "DUPLICATE KEY(id) "
                + "DISTRIBUTED BY HASH(id) BUCKETS 1 "
                + "PROPERTIES ('replication_num'='1');");
    }

    @Test
    public void testS2IndexEnabled() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                "st_contains(st_geomfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "S2INDEX: ON");
    }

    @Test
    public void testS2IndexDisabled() throws Exception {
        boolean orig = Config.enable_experimental_s2_index;
        try {
            Config.enable_experimental_s2_index = false;
            String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                    "st_contains(st_geomfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
            String plan = getFragmentPlan(sql);
            assertNotContains(plan, "S2INDEX: ON");
        } finally {
            Config.enable_experimental_s2_index = orig;
        }
    }

    @Test
    public void testNoBboxPredicateInjection() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                "st_contains(st_geomfromtext('POLYGON ((10 20, 30 20, 30 40, 10 40, 10 20))'), location)";
        String plan = getFragmentPlan(sql);
        assertNotContains(plan, "st_x");
        assertNotContains(plan, "st_y");
    }

    @Test
    public void testPredicatePreserved() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                "st_contains(st_geomfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "st_contains");
    }

    @Test
    public void testS2IndexWithVarbinaryColumn() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo_varbinary WHERE " +
                "st_contains(st_geomfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "S2INDEX: ON");
    }

    @Test
    public void testS2IndexWithVarchar255Column() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo_varchar255 WHERE " +
                "st_contains(st_geomfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "S2INDEX: ON");
    }

    @Test
    public void testS2IndexWithGeometryFromText() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                "st_contains(st_geometryfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "S2INDEX: ON");
    }

    @Test
    public void testS2IndexVarbinaryPredicatePreserved() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo_varbinary WHERE " +
                "st_contains(st_geomfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "st_contains");
    }

    @Test
    public void testS2IndexWithStCircle() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                "st_contains(st_circle(0.5, 0.5, 50000), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "S2INDEX: ON");
    }

    @Test
    public void testS2IndexStCirclePredicatePreserved() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                "st_contains(st_circle(0.5, 0.5, 50000), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "st_contains");
    }

    @Test
    public void testS2IndexWithStPolygon() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                "st_contains(st_polygon('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "S2INDEX: ON");
    }

    @Test
    public void testS2IndexDefaultCovererParamsNotShown() throws Exception {
        String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                "st_contains(st_geomfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
        String plan = getFragmentPlan(sql);
        assertContains(plan, "S2INDEX: ON");
        assertNotContains(plan, "max_cells");
        assertNotContains(plan, "max_level");
    }

    @Test
    public void testS2IndexCustomCovererParams() throws Exception {
        ConnectContext ctx = connectContext;
        int origCells = ctx.getSessionVariable().getS2IndexMaxCells();
        int origLevel = ctx.getSessionVariable().getS2IndexMaxLevel();
        try {
            ctx.getSessionVariable().setS2IndexMaxCells(50);
            ctx.getSessionVariable().setS2IndexMaxLevel(25);
            String sql = "SELECT * FROM test.test_s2_geo WHERE " +
                    "st_contains(st_geomfromtext('POLYGON ((0 0, 1 0, 1 1, 0 1, 0 0))'), location)";
            String plan = getFragmentPlan(sql);
            assertContains(plan, "S2INDEX: ON");
            assertContains(plan, "max_cells: 50");
            assertContains(plan, "max_level: 25");
        } finally {
            ctx.getSessionVariable().setS2IndexMaxCells(origCells);
            ctx.getSessionVariable().setS2IndexMaxLevel(origLevel);
        }
    }
}
