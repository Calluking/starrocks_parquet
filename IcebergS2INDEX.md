# S2 Spatial Index for Iceberg Tables

## Overview

This extends the existing S2 spatial index (originally OLAP-only) to work with Iceberg tables.
When a query contains `ST_Contains(polygon, geom_column)` on an Iceberg table with a VARBINARY
geometry column (WKB format), StarRocks automatically applies S2 cell-based pre-filtering to
skip non-matching rows before the expensive exact containment test.

The feature is **auto-detected** -- no `CREATE INDEX` is needed. The optimizer recognizes
`ST_Contains` predicates on Iceberg scan operators and enables the filter transparently.

## Architecture

```
FE: RewriteToSpatialPlanRuleForIceberg
    ↓  detects ST_Contains on LOGICAL_ICEBERG_SCAN
    ↓  sets SpatialSearchOptions (WKT, column name)
    ↓  propagates through Physical → IcebergScanNode → Thrift

BE: HiveDataSource reads TSpatialSearchOptions from THdfsScanNode
    ↓  builds SpatialSearchOption (covering cells computed lazily)
    ↓  passes to HdfsScannerParams

    HdfsScanner::get_next()
    ↓  after do_get_next() returns a chunk
    ↓  _apply_s2_cell_filter(): decode WKB → lat/lng → check S2 covering
    ↓  filter chunk before conjunct evaluation (ST_Contains)
```

## File Inventory

### Thrift

| File | Change |
|------|--------|
| `gensrc/thrift/PlanNodes.thrift` | Added `spatial_column_name` (field 5) to `TSpatialSearchOptions`; added `spatial_search_options` (field 26) to `THdfsScanNode` |

### Frontend (Java)

| File | Change |
|------|--------|
| `fe/.../rule/transformation/RewriteToSpatialPlanRuleForIceberg.java` | **New.** Optimizer rule matching `LOGICAL_ICEBERG_SCAN` with `ST_Contains`. No index required -- auto-detects by predicate shape. |
| `fe/.../rule/RuleType.java` | Added `TF_SPATIAL_REWRITE_RULE_ICEBERG` |
| `fe/.../rule/RuleSet.java` | Registered the new rule in `SPATIAL_REWRITE_RULES` |
| `fe/.../common/SpatialSearchOptions.java` | Added `spatialColumnName` field; serializes to `TSpatialSearchOptions.spatial_column_name` |
| `fe/.../operator/logical/LogicalIcebergScanOperator.java` | Added `spatialSearchOptions` field, getter/setter, builder propagation |
| `fe/.../operator/physical/PhysicalIcebergScanOperator.java` | Added `spatialSearchOptions` field; copied from logical operator in constructor |
| `fe/.../planner/IcebergScanNode.java` | Added `spatialSearchOptions` field; serialized in `toThrift()`; shown in EXPLAIN output |
| `fe/.../sql/plan/PlanFragmentBuilder.java` | Wires `spatialSearchOptions` from `PhysicalIcebergScanOperator` to `IcebergScanNode` |

### Backend (C++)

| File | Change |
|------|--------|
| `be/src/storage/index/s2/wkb_point_decoder.h` | **New.** Header-only WKB Point decoder (21-byte → lat/lng). Handles LE and BE byte orders. |
| `be/src/storage/index/s2/s2_sidecar_index_manager.h/.cpp` | **New.** Manages cached `.s2pi` sidecar files for external data files. Provides `get_cached()` and `build_and_cache()`. |
| `be/src/storage/index/s2/s2_index_filter.h/.cpp` | Added `point_in_covering()` method for checking if a point falls within covering cells |
| `be/src/exec/hdfs_scanner/hdfs_scanner.h` | Added `SpatialSearchOption` forward declaration; added `spatial_search_option` and `spatial_column_name` to `HdfsScannerParams`; added `_apply_s2_cell_filter()` and `_s2_geom_column_index` to `HdfsScanner`. Added `force_active_slot_ids` to `HdfsScannerContext` for forcing geometry column to ACTIVE during late materialization. |
| `be/src/exec/hdfs_scanner/hdfs_scanner.cpp` | Implemented `_apply_s2_cell_filter()`: decodes WKB, checks S2 covering, filters chunk. Integrated into `get_next()` before conjunct evaluation. Populates `force_active_slot_ids` with geometry column slot ID when S2 is enabled. Added VLOG pre-check inspecting geometry column data before S2 filter. |
| `be/src/connector/hive_connector.cpp` | Reads `spatial_search_options` from Thrift and populates `HdfsScannerParams` |
| `be/src/common/config.h` | Added `s2_sidecar_index_cache_dir` and `s2_sidecar_index_cache_max_bytes` |
| `be/src/storage/CMakeLists.txt` | Added `s2_sidecar_index_manager.cpp` |
| `be/src/formats/parquet/group_reader.h` | Added `force_active_slot_ids` pointer to `GroupReaderParam` |
| `be/src/formats/parquet/group_reader.cpp` | Uses `force_active_slot_ids` to force geometry column to ACTIVE (not lazy) during `_process_columns_and_conjunct_ctxs()`. Added VLOG diagnostics for ACTIVE/LAZY classification. |
| `be/src/formats/parquet/file_reader.cpp` | Passes `force_active_slot_ids` from `HdfsScannerContext` to `GroupReaderParam` |
| `be/src/formats/parquet/scalar_column_reader.cpp` | Added VLOG in `fill_dst_column` logging lazy_decode/lazy_convert flags for diagnostic purposes |

### Tests

| File | Description |
|------|-------------|
| `be/test/storage/index/s2/wkb_point_decoder_test.cpp` | **New.** WKB decode correctness (LE, BE, edge cases) |
| `be/test/storage/index/s2/s2_sidecar_index_manager_test.cpp` | **New.** Cache miss, build+cache roundtrip, cache hit |
| `fe/.../rule/transformation/RewriteToSpatialPlanRuleForIcebergTest.java` | **New.** Rule check/transform with various predicate shapes |

## Configuration

| Parameter | Default | Description |
|-----------|---------|-------------|
| `enable_experimental_s2_index` (FE) | `false` | Feature gate for S2 index (shared with OLAP) |
| `s2_sidecar_index_cache_dir` (BE) | `""` (→ `$STARROCKS_HOME/data/s2_index_cache/`) | Directory for cached sidecar .s2pi files |
| `s2_sidecar_index_cache_max_bytes` (BE) | `10737418240` (10 GB) | Maximum cache size |

## Query Flow

1. User writes: `SELECT * FROM iceberg_table WHERE ST_Contains(ST_GeomFromText('POLYGON(...)'), geom_col)`
2. FE optimizer matches `RewriteToSpatialPlanRuleForIceberg`, sets `SpatialSearchOptions`
3. EXPLAIN shows `S2INDEX: ON`
4. BE receives scan with `TSpatialSearchOptions`; computes S2 covering cells from WKT polygon
5. For each chunk returned by Parquet reader:
   - Decode each row's WKB point → lat/lng
   - Check if point's S2CellId falls within any covering cell
   - Filter out non-matching rows (fast O(C) per row, C ≈ 30 covering cells)
6. Remaining rows are evaluated with the exact `ST_Contains` function

## Known Issues & Fixes

### Dict Filter + `is_decode_needed=false` Causing All-Null Geometry Column

**Problem:** The geometry column (VARBINARY) is correctly classified as ACTIVE (it has `st_contains`
conjuncts in `conjunct_ctxs_by_slot`). However, `TypeDescriptor::is_string_type()` returns `true`
for `TYPE_VARBINARY`, so `ScalarColumnReader::try_to_use_dict_filter()` creates a `_dict_filter_ctx`
when all pages are dict-encoded. The `_dict_filter_ctx` is initialized with
`is_decode_needed = column.decode_needed`, which is `false` when the geometry column is not in the
SELECT output. This causes `_need_lazy_decode = true`, and `_fill_dst_column_impl<true, false>()`
hits the path:
```cpp
if (_dict_filter_ctx != nullptr && !_dict_filter_ctx->is_decode_needed) {
    dst->as_mutable_raw_ptr()->append_default(src->size());  // ALL NULLS
}
```
The S2 filter then sees 100% null rows → filters everything → 0 results.

**Fix (two layers):**
1. **Skip dict filter for force-active columns:** In `GroupReader::_process_columns_and_conjunct_ctxs()`,
   if a slot_id is in `force_active_slot_ids`, skip `_try_to_use_dict_filter()` and treat the
   conjunct as a regular left conjunct. This prevents `_dict_filter_ctx` creation entirely.
2. **Force `decode_needed=true`:** In `HdfsScanner::_build_scanner_context()`, after populating
   `force_active_slot_ids`, set `decode_needed = true` for all materialized columns whose slot_id
   is in the set. This ensures that even if dict filter is somehow triggered, `is_decode_needed=true`
   causes `_fill_dst_column_impl` to call `_dict_decode()` instead of appending nulls.

**Verification:** Query with `enable_experimental_s2_index=true` should return the same non-zero
results as with `enable_experimental_s2_index=false`. With `GLOG_v=1`, logs should show:
- `S2 filter: forcing geometry column '...' slot_id=N to ACTIVE`
- `S2 filter: skipping dict filter for slot_id=N`
- `S2 filter: fill_dst_column lazy_decode=0` (NOT 1)
- `S2 filter pre-check: rows=... null_count=0 total_bytes=...` (total_bytes > 0)
- `S2 filter stats: not_in_covering > 0` (actual filtering, not all-null)

## Differences from OLAP S2 Index

| Aspect | OLAP | Iceberg |
|--------|------|---------|
| Index creation | Explicit `CREATE INDEX ... USING S2` | Auto-detected from `ST_Contains` predicate |
| Geometry format | StarRocks internal binary | WKB (Well-Known Binary) |
| Index storage | Per-segment `.s2pi` in tablet | Sidecar `.s2pi` in BE cache directory |
| Column identification | By unique column ID | By column name |
| Index lifecycle | Managed by tablet compaction | Cached with LRU eviction |
