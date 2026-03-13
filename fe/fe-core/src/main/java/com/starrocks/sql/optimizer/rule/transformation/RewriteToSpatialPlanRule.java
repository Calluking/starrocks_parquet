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
import com.starrocks.catalog.ColumnId;
import com.starrocks.catalog.FunctionSet;
import com.starrocks.catalog.Index;
import com.starrocks.catalog.OlapTable;
import com.starrocks.common.Config;
import com.starrocks.common.SpatialSearchOptions;
import com.starrocks.qe.SessionVariable;
import com.starrocks.sql.ast.IndexDef;
import com.starrocks.sql.optimizer.OptExpression;
import com.starrocks.sql.optimizer.OptimizerContext;
import com.starrocks.sql.optimizer.operator.OperatorType;
import com.starrocks.sql.optimizer.operator.logical.LogicalOlapScanOperator;
import com.starrocks.sql.optimizer.operator.pattern.Pattern;
import com.starrocks.sql.optimizer.operator.scalar.CallOperator;
import com.starrocks.sql.optimizer.operator.scalar.CastOperator;
import com.starrocks.sql.optimizer.operator.scalar.ColumnRefOperator;
import com.starrocks.sql.optimizer.operator.scalar.CompoundPredicateOperator;
import com.starrocks.sql.optimizer.operator.scalar.ConstantOperator;
import com.starrocks.sql.optimizer.operator.scalar.ScalarOperator;
import com.starrocks.sql.optimizer.rule.RuleType;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

public class RewriteToSpatialPlanRule extends TransformationRule {

    public RewriteToSpatialPlanRule() {
        super(RuleType.TF_SPATIAL_REWRITE_RULE,
                Pattern.create(OperatorType.LOGICAL_OLAP_SCAN));
    }

    @Override
    public boolean check(OptExpression input, OptimizerContext context) {
        if (!Config.enable_experimental_s2_index) {
            return false;
        }

        LogicalOlapScanOperator scanOp = (LogicalOlapScanOperator) input.getOp();
        if (!(scanOp.getTable() instanceof OlapTable)) {
            return false;
        }

        ScalarOperator predicate = scanOp.getPredicate();
        if (predicate == null) {
            return false;
        }

        return !findAllStContainsPredicates(predicate).isEmpty();
    }

    @Override
    public List<OptExpression> transform(OptExpression input, OptimizerContext context) {
        LogicalOlapScanOperator scanOp = (LogicalOlapScanOperator) input.getOp();
        OlapTable table = (OlapTable) scanOp.getTable();
        ScalarOperator predicate = scanOp.getPredicate();

        List<CallOperator> stContainsCalls = findAllStContainsPredicates(predicate);
        if (stContainsCalls.isEmpty()) {
            return Collections.emptyList();
        }

        // Try each ST_CONTAINS predicate until we find one with an indexed column
        String queryWkt = null;
        Column locationColumn = null;
        for (CallOperator stContainsCall : stContainsCalls) {
            String wkt = extractQueryWkt(stContainsCall);
            if (wkt == null) {
                continue;
            }

            ColumnRefOperator colRef = extractLocationColumn(stContainsCall);
            if (colRef == null) {
                continue;
            }

            Column col = findColumnByRef(table, scanOp, colRef);
            if (col == null) {
                continue;
            }

            Index s2Index = findS2Index(table, col);
            if (s2Index != null) {
                queryWkt = wkt;
                locationColumn = col;
                break;
            }
        }

        if (queryWkt == null || locationColumn == null) {
            return Collections.emptyList();
        }

        SpatialSearchOptions options = new SpatialSearchOptions();
        options.setEnableUseS2Index(true);
        options.setQueryShapeWkt(queryWkt);
        options.setSpatialPredicate(FunctionSet.ST_CONTAINS);
        options.setSpatialColumnId(locationColumn.getUniqueId());
        SessionVariable sv = context.getSessionVariable();
        options.setS2MaxCells(sv.getS2IndexMaxCells());
        options.setS2MaxLevel(sv.getS2IndexMaxLevel());

        LogicalOlapScanOperator.Builder builder = new LogicalOlapScanOperator.Builder();
        builder.withOperator(scanOp);
        builder.setSpatialSearchOptions(options);
        builder.setPredicate(predicate);

        return List.of(OptExpression.create(builder.build(), input.getInputs()));
    }

    private List<CallOperator> findAllStContainsPredicates(ScalarOperator op) {
        List<CallOperator> result = new ArrayList<>();
        collectStContainsPredicates(op, result);
        return result;
    }

    private void collectStContainsPredicates(ScalarOperator op, List<CallOperator> result) {
        if (op instanceof CallOperator) {
            CallOperator call = (CallOperator) op;
            if (FunctionSet.ST_CONTAINS.equalsIgnoreCase(call.getFnName())) {
                result.add(call);
            }
        }
        if (op instanceof CompoundPredicateOperator) {
            for (ScalarOperator child : op.getChildren()) {
                collectStContainsPredicates(child, result);
            }
        }
    }

    private String extractQueryWkt(CallOperator stContainsCall) {
        if (stContainsCall.getChildren().size() < 2) {
            return null;
        }
        ScalarOperator firstArg = stContainsCall.getChild(0);

        if (firstArg instanceof CastOperator) {
            firstArg = firstArg.getChild(0);
        }

        if (firstArg instanceof CallOperator) {
            CallOperator geomCall = (CallOperator) firstArg;
            if (isGeometryConstructor(geomCall.getFnName())) {
                if (!geomCall.getChildren().isEmpty()) {
                    ScalarOperator wktArg = geomCall.getChild(0);
                    if (wktArg instanceof CastOperator) {
                        wktArg = wktArg.getChild(0);
                    }
                    if (wktArg instanceof ConstantOperator) {
                        return ((ConstantOperator) wktArg).getVarchar();
                    }
                }
            } else if (FunctionSet.ST_CIRCLE.equalsIgnoreCase(geomCall.getFnName())) {
                return extractCircleWkt(geomCall);
            }
        }

        if (firstArg instanceof ConstantOperator) {
            ConstantOperator constOp = (ConstantOperator) firstArg;
            if (constOp.getType().isStringType() && !constOp.isNull()) {
                String value = constOp.getVarchar();
                if (value != null && looksLikeWkt(value)) {
                    return value;
                }
            }
        }

        return null;
    }

    private boolean isGeometryConstructor(String fnName) {
        return FunctionSet.ST_GEOMETRYFROMTEXT.equalsIgnoreCase(fnName) ||
                FunctionSet.ST_GEOMFROMTEXT.equalsIgnoreCase(fnName) ||
                FunctionSet.ST_POLYGON.equalsIgnoreCase(fnName) ||
                FunctionSet.ST_POLYFROMTEXT.equalsIgnoreCase(fnName) ||
                FunctionSet.ST_POLYGONFROMTEXT.equalsIgnoreCase(fnName) ||
                FunctionSet.ST_LINEFROMTEXT.equalsIgnoreCase(fnName) ||
                FunctionSet.ST_LINESTRINGFROMTEXT.equalsIgnoreCase(fnName);
    }

    private boolean looksLikeWkt(String value) {
        String upper = value.stripLeading().toUpperCase();
        return upper.startsWith("POLYGON") || upper.startsWith("MULTIPOLYGON") ||
                upper.startsWith("LINESTRING") || upper.startsWith("MULTILINESTRING") ||
                upper.startsWith("POINT") || upper.startsWith("MULTIPOINT") ||
                upper.startsWith("GEOMETRYCOLLECTION") || upper.startsWith("CIRCLE");
    }

    private String extractCircleWkt(CallOperator circleCall) {
        if (circleCall.getChildren().size() != 3) {
            return null;
        }
        Double lng = extractConstantDouble(circleCall.getChild(0));
        Double lat = extractConstantDouble(circleCall.getChild(1));
        Double radius = extractConstantDouble(circleCall.getChild(2));
        if (lng == null || lat == null || radius == null) {
            return null;
        }
        return "CIRCLE ((" + lng + " " + lat + "), " + radius + ")";
    }

    private Double extractConstantDouble(ScalarOperator op) {
        if (op instanceof CastOperator) {
            op = op.getChild(0);
        }
        if (!(op instanceof ConstantOperator)) {
            return null;
        }
        ConstantOperator constOp = (ConstantOperator) op;
        if (constOp.isNull()) {
            return null;
        }
        try {
            return constOp.getDouble();
        } catch (Exception e1) {
            // getDouble() fails for integer types (value is Integer/Long, not Double).
            // Fall back to getInt() or getBigint() and widen to double.
            try {
                if (constOp.getType().isBigint()) {
                    return (double) constOp.getBigint();
                }
                return (double) constOp.getInt();
            } catch (Exception e2) {
                return null;
            }
        }
    }

    private ColumnRefOperator extractLocationColumn(CallOperator stContainsCall) {
        if (stContainsCall.getChildren().size() < 2) {
            return null;
        }
        ScalarOperator secondArg = stContainsCall.getChild(1);
        while (secondArg instanceof CastOperator) {
            secondArg = secondArg.getChild(0);
        }
        if (secondArg instanceof ColumnRefOperator) {
            return (ColumnRefOperator) secondArg;
        }
        return null;
    }

    private Column findColumnByRef(OlapTable table, LogicalOlapScanOperator scanOp, ColumnRefOperator colRef) {
        for (var entry : scanOp.getColumnMetaToColRefMap().entrySet()) {
            if (entry.getValue().equals(colRef)) {
                return table.getColumn(entry.getKey().getName());
            }
        }
        return null;
    }

    private Index findS2Index(OlapTable table, Column column) {
        List<Index> indexes = table.getIndexes();
        if (indexes == null) {
            return null;
        }
        ColumnId colId = column.getColumnId();
        for (Index index : indexes) {
            if (index.getIndexType() == IndexDef.IndexType.S2 &&
                    index.getColumns().contains(colId)) {
                return index;
            }
        }
        return null;
    }
}
