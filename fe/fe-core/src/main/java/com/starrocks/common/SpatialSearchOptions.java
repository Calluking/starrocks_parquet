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

package com.starrocks.common;

import com.starrocks.thrift.TSpatialSearchOptions;

public class SpatialSearchOptions {
    private boolean enableUseS2Index = false;
    private String queryShapeWkt = "";
    private String spatialPredicate = "";
    private int spatialColumnId = -1;
    private int s2MaxCells = 30;
    private int s2MaxLevel = 20;
    private String spatialColumnName = "";

    public boolean isEnableUseS2Index() {
        return enableUseS2Index;
    }

    public void setEnableUseS2Index(boolean enableUseS2Index) {
        this.enableUseS2Index = enableUseS2Index;
    }

    public String getQueryShapeWkt() {
        return queryShapeWkt;
    }

    public void setQueryShapeWkt(String queryShapeWkt) {
        this.queryShapeWkt = queryShapeWkt;
    }

    public String getSpatialPredicate() {
        return spatialPredicate;
    }

    public void setSpatialPredicate(String spatialPredicate) {
        this.spatialPredicate = spatialPredicate;
    }

    public int getSpatialColumnId() {
        return spatialColumnId;
    }

    public void setSpatialColumnId(int spatialColumnId) {
        this.spatialColumnId = spatialColumnId;
    }

    public int getS2MaxCells() {
        return s2MaxCells;
    }

    public void setS2MaxCells(int s2MaxCells) {
        this.s2MaxCells = s2MaxCells;
    }

    public int getS2MaxLevel() {
        return s2MaxLevel;
    }

    public void setS2MaxLevel(int s2MaxLevel) {
        this.s2MaxLevel = s2MaxLevel;
    }

    public String getSpatialColumnName() {
        return spatialColumnName;
    }

    public void setSpatialColumnName(String spatialColumnName) {
        this.spatialColumnName = spatialColumnName;
    }

    public TSpatialSearchOptions toThrift() {
        TSpatialSearchOptions opts = new TSpatialSearchOptions();
        opts.setEnable_use_s2_index(this.enableUseS2Index);
        opts.setQuery_shape_wkt(queryShapeWkt);
        opts.setSpatial_predicate(spatialPredicate);
        opts.setSpatial_column_id(spatialColumnId);
        opts.setS2_max_cells(this.s2MaxCells);
        opts.setS2_max_level(this.s2MaxLevel);
        if (spatialColumnName != null && !spatialColumnName.isEmpty()) {
            opts.setSpatial_column_name(spatialColumnName);
        }
        return opts;
    }

    public String getExplainString(String prefix) {
        StringBuilder sb = new StringBuilder();
        sb.append(prefix).append("S2INDEX: ON\n");
        sb.append(prefix).append("  Predicate: ").append(spatialPredicate).append("\n");
        sb.append(prefix).append("  Query Shape: ").append(queryShapeWkt).append("\n");
        if (s2MaxCells != 30 || s2MaxLevel != 20) {
            sb.append(prefix).append("  max_cells: ").append(s2MaxCells).append("\n");
            sb.append(prefix).append("  max_level: ").append(s2MaxLevel).append("\n");
        }
        return sb.toString();
    }
}
