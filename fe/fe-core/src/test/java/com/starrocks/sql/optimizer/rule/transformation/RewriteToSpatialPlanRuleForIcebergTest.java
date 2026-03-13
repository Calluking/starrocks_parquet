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

package com.starrocks.sql.optimizer.rule.transformation;

import com.starrocks.catalog.Column;
import com.starrocks.catalog.FunctionSet;
import com.starrocks.catalog.IcebergTable;
import com.starrocks.common.Config;
import com.starrocks.common.SpatialSearchOptions;
import com.starrocks.qe.SessionVariable;
import com.starrocks.sql.optimizer.OptExpression;
import com.starrocks.sql.optimizer.OptimizerContext;
import com.starrocks.sql.optimizer.operator.logical.LogicalIcebergScanOperator;
import com.starrocks.sql.optimizer.operator.scalar.CallOperator;
import com.starrocks.sql.optimizer.operator.scalar.ColumnRefOperator;
import com.starrocks.sql.optimizer.operator.scalar.ConstantOperator;
import com.starrocks.sql.optimizer.operator.scalar.ScalarOperator;
import com.starrocks.type.BooleanType;
import com.starrocks.type.IntegerType;
import com.starrocks.type.VarbinaryType;
import com.starrocks.type.VarcharType;
import mockit.Expectations;
import mockit.Mocked;
import org.junit.jupiter.api.Assertions;
import org.junit.jupiter.api.BeforeEach;
import org.junit.jupiter.api.Test;

import java.util.HashMap;
import java.util.List;
import java.util.Map;

public class RewriteToSpatialPlanRuleForIcebergTest {

    private RewriteToSpatialPlanRuleForIceberg rule;

    @Mocked
    private IcebergTable icebergTable;

    @Mocked
    private OptimizerContext optimizerContext;

    @Mocked
    private SessionVariable sessionVariable;

    @BeforeEach
    public void setUp() {
        rule = new RewriteToSpatialPlanRuleForIceberg();
        Config.enable_experimental_s2_index = true;
        new Expectations() {
            {
                optimizerContext.getSessionVariable();
                result = sessionVariable;
                minTimes = 0;
            }
        };
    }

    private LogicalIcebergScanOperator createScanOp(ScalarOperator predicate) {
        Column geomCol = new Column("geom", VarbinaryType.VARBINARY);
        Column idCol = new Column("id", IntegerType.INT);
        ColumnRefOperator geomRef = new ColumnRefOperator(1, VarbinaryType.VARBINARY, "geom", true);
        ColumnRefOperator idRef = new ColumnRefOperator(2, IntegerType.INT, "id", true);

        Map<ColumnRefOperator, Column> colRefToColumnMetaMap = new HashMap<>();
        colRefToColumnMetaMap.put(geomRef, geomCol);
        colRefToColumnMetaMap.put(idRef, idCol);

        Map<Column, ColumnRefOperator> columnMetaToColRefMap = new HashMap<>();
        columnMetaToColRefMap.put(geomCol, geomRef);
        columnMetaToColRefMap.put(idCol, idRef);

        return new LogicalIcebergScanOperator(
                icebergTable, colRefToColumnMetaMap, columnMetaToColRefMap, -1, predicate);
    }

    @Test
    public void testCheckReturnsFalseWhenDisabled() {
        Config.enable_experimental_s2_index = false;

        ColumnRefOperator geomRef = new ColumnRefOperator(1, VarbinaryType.VARBINARY, "geom", true);
        CallOperator stContains = new CallOperator(
                FunctionSet.ST_CONTAINS, BooleanType.BOOLEAN,
                List.of(ConstantOperator.createVarchar("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))"), geomRef));

        LogicalIcebergScanOperator scanOp = createScanOp(stContains);
        OptExpression input = OptExpression.create(scanOp);

        Assertions.assertFalse(rule.check(input, optimizerContext));

        Config.enable_experimental_s2_index = true;
    }

    @Test
    public void testCheckReturnsFalseWhenNoPredicate() {
        LogicalIcebergScanOperator scanOp = createScanOp(null);
        OptExpression input = OptExpression.create(scanOp);

        Assertions.assertFalse(rule.check(input, optimizerContext));
    }

    @Test
    public void testCheckReturnsTrueForStContains() {
        ColumnRefOperator geomRef = new ColumnRefOperator(1, VarbinaryType.VARBINARY, "geom", true);
        CallOperator stContains = new CallOperator(
                FunctionSet.ST_CONTAINS, BooleanType.BOOLEAN,
                List.of(ConstantOperator.createVarchar("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))"), geomRef));

        LogicalIcebergScanOperator scanOp = createScanOp(stContains);
        OptExpression input = OptExpression.create(scanOp);

        Assertions.assertTrue(rule.check(input, optimizerContext));
    }

    @Test
    public void testTransformSetsSpatialOptions() {
        ColumnRefOperator geomRef = new ColumnRefOperator(1, VarbinaryType.VARBINARY, "geom", true);
        CallOperator stContains = new CallOperator(
                FunctionSet.ST_CONTAINS, BooleanType.BOOLEAN,
                List.of(ConstantOperator.createVarchar("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))"), geomRef));

        LogicalIcebergScanOperator scanOp = createScanOp(stContains);
        OptExpression input = OptExpression.create(scanOp);

        List<OptExpression> result = rule.transform(input, optimizerContext);
        Assertions.assertEquals(1, result.size());

        LogicalIcebergScanOperator newScanOp = (LogicalIcebergScanOperator) result.get(0).getOp();
        SpatialSearchOptions opts = newScanOp.getSpatialSearchOptions();
        Assertions.assertNotNull(opts);
        Assertions.assertTrue(opts.isEnableUseS2Index());
        Assertions.assertEquals("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))", opts.getQueryShapeWkt());
        Assertions.assertEquals(FunctionSet.ST_CONTAINS, opts.getSpatialPredicate());
        Assertions.assertEquals("geom", opts.getSpatialColumnName());
    }

    @Test
    public void testTransformWithGeomFromText() {
        ColumnRefOperator geomRef = new ColumnRefOperator(1, VarbinaryType.VARBINARY, "geom", true);
        CallOperator geomFromText = new CallOperator(
                FunctionSet.ST_GEOMFROMTEXT, VarcharType.VARCHAR,
                List.of(ConstantOperator.createVarchar("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))")));
        CallOperator stContains = new CallOperator(
                FunctionSet.ST_CONTAINS, BooleanType.BOOLEAN,
                List.of(geomFromText, geomRef));

        LogicalIcebergScanOperator scanOp = createScanOp(stContains);
        OptExpression input = OptExpression.create(scanOp);

        List<OptExpression> result = rule.transform(input, optimizerContext);
        Assertions.assertEquals(1, result.size());

        LogicalIcebergScanOperator newScanOp = (LogicalIcebergScanOperator) result.get(0).getOp();
        SpatialSearchOptions opts = newScanOp.getSpatialSearchOptions();
        Assertions.assertTrue(opts.isEnableUseS2Index());
        Assertions.assertEquals("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))", opts.getQueryShapeWkt());
    }

    @Test
    public void testTransformWithStPolygon() {
        ColumnRefOperator geomRef = new ColumnRefOperator(1, VarbinaryType.VARBINARY, "geom", true);
        CallOperator stPolygon = new CallOperator(
                FunctionSet.ST_POLYGON, VarcharType.VARCHAR,
                List.of(ConstantOperator.createVarchar("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))")));
        CallOperator stContains = new CallOperator(
                FunctionSet.ST_CONTAINS, BooleanType.BOOLEAN,
                List.of(stPolygon, geomRef));

        LogicalIcebergScanOperator scanOp = createScanOp(stContains);
        OptExpression input = OptExpression.create(scanOp);

        List<OptExpression> result = rule.transform(input, optimizerContext);
        Assertions.assertEquals(1, result.size());

        LogicalIcebergScanOperator newScanOp = (LogicalIcebergScanOperator) result.get(0).getOp();
        SpatialSearchOptions opts = newScanOp.getSpatialSearchOptions();
        Assertions.assertTrue(opts.isEnableUseS2Index());
        Assertions.assertEquals("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))", opts.getQueryShapeWkt());
    }

    @Test
    public void testTransformWithStCircle() {
        ColumnRefOperator geomRef = new ColumnRefOperator(1, VarbinaryType.VARBINARY, "geom", true);
        CallOperator stCircle = new CallOperator(
                FunctionSet.ST_CIRCLE, VarcharType.VARCHAR,
                List.of(ConstantOperator.createDouble(121.47),
                        ConstantOperator.createDouble(31.23),
                        ConstantOperator.createDouble(1000.0)));
        CallOperator stContains = new CallOperator(
                FunctionSet.ST_CONTAINS, BooleanType.BOOLEAN,
                List.of(stCircle, geomRef));

        LogicalIcebergScanOperator scanOp = createScanOp(stContains);
        OptExpression input = OptExpression.create(scanOp);

        List<OptExpression> result = rule.transform(input, optimizerContext);
        Assertions.assertEquals(1, result.size());

        LogicalIcebergScanOperator newScanOp = (LogicalIcebergScanOperator) result.get(0).getOp();
        SpatialSearchOptions opts = newScanOp.getSpatialSearchOptions();
        Assertions.assertTrue(opts.isEnableUseS2Index());
        Assertions.assertEquals("CIRCLE ((121.47 31.23), 1000.0)", opts.getQueryShapeWkt());
    }

    @Test
    public void testTransformReturnsEmptyWhenNoLocationColumn() {
        CallOperator stContains = new CallOperator(
                FunctionSet.ST_CONTAINS, BooleanType.BOOLEAN,
                List.of(ConstantOperator.createVarchar("POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))"),
                        ConstantOperator.createVarchar("not a column")));

        LogicalIcebergScanOperator scanOp = createScanOp(stContains);
        OptExpression input = OptExpression.create(scanOp);

        List<OptExpression> result = rule.transform(input, optimizerContext);
        Assertions.assertTrue(result.isEmpty());
    }
}
