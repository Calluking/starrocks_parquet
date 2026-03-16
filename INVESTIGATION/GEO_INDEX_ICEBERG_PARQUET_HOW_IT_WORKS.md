# How Geo Index Support Works for Iceberg Parquet Data in This StarRocks Fork

## Summary

This fork extends StarRocks' existing S2-based spatial filtering so it can accelerate
queries on Iceberg tables backed by Parquet files whose geometry column is stored as
WKB in a `VARBINARY` column.

The optimization targets query shapes like:

```sql
SELECT *
FROM iceberg_tbl
WHERE ST_Contains(ST_GeomFromText('POLYGON((...))'), geom);
```

At a high level:

1. The FE optimizer recognizes `ST_Contains(query_shape, geom_column)` on an Iceberg scan.
2. It extracts the query shape WKT and geometry column name.
3. That metadata is attached to the Iceberg scan plan and sent to the BE through Thrift.
4. The BE Parquet scan path eagerly reads the geometry column even under late materialization.
5. For each returned chunk, the BE decodes each row's WKB point and checks whether it falls
   inside the S2 covering cells of the query shape.
6. Rows outside the covering are dropped before the exact `ST_Contains` predicate runs.

This is not a traditional persistent secondary index on the Iceberg table metadata. It is a
planner + scan-time prefilter built on S2 coverings.

## What Was Added in FE

### 1. A dedicated optimizer rule for Iceberg scans

The main entry point is:

- `fe/fe-core/src/main/java/com/starrocks/sql/optimizer/rule/transformation/RewriteToSpatialPlanRuleForIceberg.java`

This rule:

- only runs when `Config.enable_experimental_s2_index` is enabled
- only matches `LOGICAL_ICEBERG_SCAN`
- searches the scan predicate tree for `ST_Contains(...)`
- extracts:
  - the query geometry WKT
  - the geometry column reference
- writes the result into `SpatialSearchOptions`

The rule supports several query-shape forms:

- raw WKT constants
- `ST_GeomFromText(...)`
- `ST_GeometryFromText(...)`
- polygon/line constructor aliases such as `ST_Polygon(...)`
- `ST_Circle(lng, lat, radius)`, which it rewrites into a `CIRCLE ((lng lat), radius)` WKT string

The geometry column is identified by column reference and then mapped back to the actual
Iceberg column name. That matters because the BE path matches the spatial column by name.

### 2. Spatial options were extended to carry the column name

File:

- `fe/fe-core/src/main/java/com/starrocks/common/SpatialSearchOptions.java`

This existing S2 options object was extended with:

- `spatialColumnName`

It already carried:

- `enableUseS2Index`
- `queryShapeWkt`
- `spatialPredicate`
- `s2MaxCells`
- `s2MaxLevel`

For Iceberg, `spatialColumnName` is the critical addition because there is no OLAP tablet
column-id based S2 index to attach to. The external file scan path needs to know which
Parquet column contains the WKB geometry payload.

### 3. Iceberg logical and physical scan operators now preserve the option

Files:

- `fe/fe-core/src/main/java/com/starrocks/sql/optimizer/operator/logical/LogicalIcebergScanOperator.java`
- `fe/fe-core/src/main/java/com/starrocks/sql/optimizer/operator/physical/PhysicalIcebergScanOperator.java`

These operators were extended with `spatialSearchOptions` so the rewrite result survives
logical-to-physical planning.

### 4. IcebergScanNode serializes the option into THdfsScanNode

File:

- `fe/fe-core/src/main/java/com/starrocks/planner/IcebergScanNode.java`

This scan node:

- prints `S2INDEX: ON/OFF` in `EXPLAIN`
- emits `spatial_search_options` into `THdfsScanNode` in `toThrift()`

This is how the feature crosses the FE/BE boundary.

## Thrift Contract Changes

File:

- `gensrc/thrift/PlanNodes.thrift`

Relevant additions:

- `TSpatialSearchOptions.spatial_column_name`
- `THdfsScanNode.spatial_search_options`

This lets external table scans receive the same spatial option object style that OLAP scans
already use, but with the extra column-name metadata needed for Iceberg/Parquet.

## What Happens in BE

### 1. Hive/Iceberg connector reads the spatial options from the plan

File:

- `be/src/connector/hive_connector.cpp`

The connector copies the incoming thrift payload into `HdfsScannerParams`:

- `query_shape_wkt`
- `spatial_predicate`
- `s2_max_cells`
- `s2_max_level`
- `spatial_column_name`

It wraps those in a shared `SpatialSearchOption` object for the scanner path.

Although the file is named `hive_connector.cpp`, that code is also part of the scan path used
for Iceberg external files.

### 2. The scanner forces the geometry column to be eagerly materialized

Files:

- `be/src/exec/hdfs_scanner/hdfs_scanner.cpp`
- `be/src/formats/parquet/file_reader.cpp`
- `be/src/formats/parquet/group_reader.h`
- `be/src/formats/parquet/group_reader.cpp`

This is one of the most important implementation details.

Parquet scans in StarRocks use late materialization and can keep some columns lazy if they are
not needed immediately. That breaks this feature, because the S2 prefilter needs the geometry
bytes before later predicate evaluation.

To fix that, `HdfsScanner::_build_scanner_context()`:

- finds the slot whose column name matches `spatial_column_name`
- inserts that slot id into `force_active_slot_ids`
- forces `decode_needed = true` for that materialized column

Then `FileReader` passes `force_active_slot_ids` into `GroupReaderParam`, and
`GroupReader::_process_columns_and_conjunct_ctxs()` uses it to:

- keep the geometry column in the active read set
- prevent it from being treated as a lazy column
- skip dictionary-filter setup for that slot when it is force-active

This is specifically guarding against a bad interaction with Parquet dict-filter/lazy-decode
behavior on `VARBINARY`.

### 3. Chunk-level S2 filtering happens after file read and before exact predicate evaluation

File:

- `be/src/exec/hdfs_scanner/hdfs_scanner.cpp`

`HdfsScanner::get_next()` now does:

1. `do_get_next()` reads a chunk from the underlying file scanner
2. if spatial search is enabled, `_apply_s2_cell_filter(chunk)` runs
3. remaining conjuncts, including exact `ST_Contains`, are evaluated afterward

So the S2 logic is a prefilter, not a replacement for the exact spatial predicate.

## How `_apply_s2_cell_filter()` Works

File:

- `be/src/exec/hdfs_scanner/hdfs_scanner.cpp`

The filter logic is row-based inside each returned chunk:

1. Resolve the geometry slot id by matching the configured `spatial_column_name`.
2. Fetch that column from the chunk.
3. Compute the query shape's S2 covering once via `SpatialSearchOption::ensure_covering()`.
4. For each row:
   - skip nulls
   - read the `VARBINARY` slice
   - decode it as a WKB point
   - convert the point to an `S2CellId`
   - test whether the point cell is contained by any covering cell
5. Build a row filter bitmap and drop rows outside the covering.

If WKB decoding fails for a row, the code does not automatically reject that row. It simply
does not use the prefilter to eliminate it, leaving correctness to the later exact predicate.

That is a good design choice: the S2 phase stays conservative.

## WKB Support Added for Iceberg Geometry Columns

File:

- `be/src/storage/index/s2/wkb_point_decoder.h`

This fork adds a lightweight WKB point decoder for the standard 21-byte WKB point layout:

- 1 byte byte-order
- 4 bytes geometry type
- 8 bytes X / longitude
- 8 bytes Y / latitude

It supports both:

- little-endian WKB
- big-endian WKB

This is the key format adaptation that makes external Parquet geometry columns usable by the
same S2 logic that already existed for StarRocks-native spatial data.

## S2 Covering Computation

Files:

- `be/src/storage/index/s2/spatial_search_option.h`
- `be/src/storage/index/s2/s2_index_filter.h`
- `be/src/storage/index/s2/s2_index_filter.cpp`

The query shape is not pre-indexed in storage. Instead, the BE computes an S2 covering from the
query WKT at runtime.

`SpatialSearchOption` lazily caches:

- `cached_covering`
- `cached_bbox`

It computes them once with `std::call_once`, using:

- `S2IndexFilter::compute_covering_and_bbox(...)`

For actual row filtering, the code uses:

- `S2IndexFilter::point_in_covering(lat, lng, covering_cell_ids)`

That function builds an `S2CellId` for the point and checks whether it falls inside any of the
query covering cells.

## Why the Parquet Late-Materialization Fix Was Needed

The code contains a real bug fix for a failure mode that would otherwise make the feature return
zero rows incorrectly.

The problem was:

- the geometry column is often not in the final `SELECT` list
- Parquet may try to use dict filter + lazy decode for that `VARBINARY` column
- if `decode_needed` stays false, a dict-filter path can append default values instead of decoded
  geometry bytes
- the geometry column then appears all-null to the S2 prefilter
- the prefilter drops everything

The fix is split across the scanner and the Parquet group reader:

- force the geometry slot into the active column set
- set `decode_needed = true`
- skip dict-filter setup for force-active geometry columns

This is a core part of making the feature work correctly on Iceberg Parquet data instead of only
looking correct at the planner level.

## Tests Added

### FE tests

File:

- `fe/fe-core/src/test/java/com/starrocks/sql/optimizer/rule/transformation/RewriteToSpatialPlanRuleForIcebergTest.java`

These tests verify:

- the rule is gated by `enable_experimental_s2_index`
- `ST_Contains` is recognized on Iceberg scans
- WKT extraction works
- geometry constructor forms are recognized
- `ST_Circle(...)` is converted into a WKT form
- `SpatialSearchOptions` is populated with the geometry column name

### BE tests

File:

- `be/test/storage/index/s2/wkb_point_decoder_test.cpp`

These tests verify WKB decoding for:

- little-endian points
- big-endian points
- short buffers
- invalid byte order
- wrong geometry type
- zero and negative coordinates

## What Is Actually "Indexed" Here

The term "geo index" needs a precise explanation for this fork.

What is active in the scan path today is:

- FE detection of spatial predicates
- BE runtime computation of an S2 covering for the query shape
- per-row WKB point decoding from Parquet
- per-row S2 covering membership checks
- chunk filtering before exact predicate evaluation

So the speedup comes from a coarse spatial prefilter, not from consulting a prebuilt Iceberg-side
index file during scan.

## Important Nuance: Sidecar Index Code Exists, but It Does Not Look Wired Into the Active Scan Path

There is additional code in:

- `be/src/storage/index/s2/s2_sidecar_index_manager.h`
- `be/src/storage/index/s2/s2_sidecar_index_manager.cpp`

and configuration in:

- `be/src/common/config.h`

for:

- `s2_sidecar_index_cache_dir`
- `s2_sidecar_index_cache_max_bytes`

This code manages cached `.s2pi` sidecar index files for external data files.

However, based on the current source tree, the sidecar manager does not appear to be invoked by
the Iceberg Parquet scan path described above. The active path I could verify from the source is
the WKB decode + `point_in_covering()` chunk filter in `HdfsScanner`.

So the most accurate reading of the current implementation is:

- the sidecar infrastructure exists
- the working Iceberg Parquet optimization is the row-level S2 covering prefilter
- a true external sidecar-backed lookup path may be planned or partially implemented, but it is
  not what the current scanner code is using

## End-to-End Execution Flow

```text
SQL with ST_Contains(...)
  -> FE RewriteToSpatialPlanRuleForIceberg
  -> SpatialSearchOptions(query WKT, predicate, geom column name, S2 params)
  -> IcebergScanNode.toThrift()
  -> THdfsScanNode.spatial_search_options
  -> hive_connector.cpp builds HdfsScannerParams
  -> HdfsScanner forces geometry column active
  -> Parquet FileReader/GroupReader eagerly reads geom VARBINARY
  -> HdfsScanner::_apply_s2_cell_filter()
  -> decode WKB point
  -> point_in_covering(...)
  -> filter rows outside S2 covering
  -> exact ST_Contains still runs on survivors
```

## Practical Bottom Line

This fork adds geo support for Iceberg Parquet by reusing StarRocks' S2 spatial-planning ideas,
but adapting them for external files in three concrete ways:

1. FE understands when an Iceberg `ST_Contains` predicate can use S2 prefiltering.
2. BE knows which Parquet column contains WKB geometry and forces it to be decoded early.
3. The scan path applies an in-memory S2 covering filter on decoded WKB points before exact
   spatial evaluation.

That combination is what makes "geo index support for Iceberg Parquet data" work in this source
tree.
