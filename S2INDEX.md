# S2 Point Index Implementation

## Overview

The S2 Point Index is a spatial index type in StarRocks that accelerates spatial range queries
(`ST_Contains`) on columns storing point geometries. It leverages Google's S2 geometry library
to map points to S2CellIds at ingestion time, then stores them as a sorted array for efficient
binary-search range queries at query time. This narrows down candidate rows based on spatial
proximity before the expensive `ST_Contains` evaluation.

Supported query shapes include polygons (via `ST_GeomFromText`) and circles (via `ST_Circle`).

### Supported Use Case

```sql
ADMIN SET FRONTEND CONFIG ("enable_experimental_s2_index" = "true");
```

```sql
CREATE TABLE geo_table (
    id BIGINT,
    location VARBINARY,
    INDEX idx_s2 (location) USING S2
) ENGINE=OLAP
DUPLICATE KEY(id)
DISTRIBUTED BY HASH(id);

-- Insert point geometries
INSERT INTO geo_table VALUES (1, ST_GeomFromText('POINT(121.47 31.23)'));

-- Polygon range query (accelerated by S2 index)
SELECT * FROM geo_table
WHERE ST_Contains(ST_GeomFromText('POLYGON((121 31, 122 31, 122 32, 121 32, 121 31))'), location);

-- Circle range query (accelerated by S2 index)
-- ST_Circle(lng, lat, radius_in_meters)
SELECT * FROM geo_table
WHERE ST_Contains(ST_Circle(121.47, 31.23, 5000), location);
```

**Constraints:**
- Column type: `VARCHAR`, `CHAR`, `STRING`, or `VARBINARY`
- Column data: binary-encoded point geometries (output of `ST_GeomFromText('POINT(...)')`)
- Table type: `DUPLICATE KEY` or `PRIMARY KEY`
- Feature gate: `enable_experimental_s2_index = true` (FE config)

## Architecture

```
┌─────────────────────────────────────────────────────────────────┐
│                    Frontend (FE) — Java                          │
│                                                                  │
│  SQL Parser ──► IndexAnalyzer ──► Schema (IndexDef.IndexType.S2) │
│                                                                  │
│  Optimizer:  RewriteToSpatialPlanRule                            │
│    1. Collects ALL ST_Contains predicates in the WHERE clause   │
│       and tries each until one matches an S2-indexed column.    │
│       Handles: ST_GeomFromText, ST_GeometryFromText,            │
│       ST_Polygon, ST_PolyFromText, ST_PolygonFromText,          │
│       ST_LineFromText, ST_LineStringFromText,                    │
│       ST_Circle(lng, lat, radius);                              │
│       unwraps nested CastOperators on geometry arg, WKT arg,    │
│       and column ref; falls back to ConstantOperator with WKT   │
│       string content (including CIRCLE WKT)                     │
│    2. Verifies S2 index exists on the column                    │
│    3. Attaches SpatialSearchOptions to scan operator            │
│                                                                  │
│  PlanFragment:  OlapScanNode.toThrift()                         │
│    → Serializes TSpatialSearchOptions with query WKT            │
└────────────────────────┬────────────────────────────────────────┘
                         │  Thrift RPC
┌────────────────────────▼────────────────────────────────────────┐
│                    Backend (BE) — C++                            │
│                                                                  │
│  Write Path:                                                     │
│    SegmentWriter → ColumnWriter → S2PointIndexWriter             │
│    → Decodes GeoPoint from binary Slice                         │
│    → Builds S2PointIndex<uint32_t> in memory (temporary)        │
│    → Extracts sorted (cell_id, row_id) pairs                    │
│    → Serializes to .s2pi file (v2 format, 12 bytes/entry)       │
│                                                                  │
│  Read Path:                                                      │
│    OlapChunkSource → TabletReaderParams → SegmentIterator        │
│    → Segment caches S2PointIndexReader (shared across queries)  │
│    → Reader loads sorted (cell_id, row_id) vector from .s2pi    │
│    → S2IndexFilter computes S2 cell covering of query polygon   │
│    → Binary search (std::lower_bound) on sorted vector          │
│    → Selectivity check: skip index if >30% of rows match       │
│    → Page-aligned ranges intersected with scan range            │
└─────────────────────────────────────────────────────────────────┘
```

## File Inventory

### Frontend (FE)

| File | Purpose |
|------|---------|
| `fe/fe-grammar/src/main/antlr/.../StarRocksLex.g4` | `S2` lexer token |
| `fe/fe-grammar/src/main/antlr/.../StarRocks.g4` | `S2` in `indexType` rule and `nonReserved` |
| `fe/fe-parser/src/main/java/.../IndexDef.java` | `S2("S2")` enum value in `IndexType` |
| `fe/fe-core/src/main/java/.../AstBuilder.java` | Maps parser token to `IndexDef.IndexType.S2` |
| `fe/fe-core/src/main/java/.../IndexAnalyzer.java` | `checkS2IndexValid()` — validates column type (explicit VARCHAR/CHAR/VARBINARY check), table type, feature flag |
| `fe/fe-core/src/main/java/.../Config.java` | `enable_experimental_s2_index = false` |
| `fe/fe-core/src/main/java/.../SpatialSearchOptions.java` | POJO for query-time spatial options, with `toThrift()` |
| `fe/fe-core/src/main/java/.../RewriteToSpatialPlanRule.java` | Optimizer rule: collects all ST_Contains predicates, tries each for S2 index match, attaches SpatialSearchOptions to scan |
| `fe/fe-core/src/main/java/.../RuleType.java` | `TF_SPATIAL_REWRITE_RULE`, `GP_SPATIAL_REWRITE` |
| `fe/fe-core/src/main/java/.../RuleSet.java` | `SPATIAL_REWRITE_RULES` rule set |
| `fe/fe-core/src/main/java/.../QueryOptimizer.java` | Applies `SPATIAL_REWRITE_RULES` after vector rewrite rules |
| `fe/fe-core/src/main/java/.../LogicalOlapScanOperator.java` | `spatialSearchOptions` field, getter, setter, builder |
| `fe/fe-core/src/main/java/.../PhysicalOlapScanOperator.java` | `spatialSearchOptions` field, propagated from logical |
| `fe/fe-core/src/main/java/.../OlapScanNode.java` | `spatialSearchOptions` → `toThrift()`, EXPLAIN output |
| `fe/fe-core/src/main/java/.../PlanFragmentBuilder.java` | Propagates options from physical operator to scan node |

### IDL (Thrift / Protobuf)

| File | Purpose |
|------|---------|
| `gensrc/thrift/Descriptors.thrift` | `S2` added to `TIndexType` enum |
| `gensrc/proto/types.proto` | `S2 = 5` added to `IndexType` enum |
| `gensrc/thrift/PlanNodes.thrift` | `TSpatialSearchOptions` struct; field 56 on `TOlapScanNode` |

### Backend (BE) — New Files

| File | Purpose |
|------|---------|
| `be/src/storage/index/s2/s2_point_index_writer.h` | Writer header (pimpl idiom to isolate S2 includes) |
| `be/src/storage/index/s2/s2_point_index_writer.cpp` | Builds `S2PointIndex<uint32_t>` in memory, extracts sorted SoA entries, serializes to `.s2pi` v3 (SoA layout) via `FileSystem::CreateSharedFromString` (supports local and cloud storage) |
| `be/src/storage/index/s2/s2_point_index_reader.h` | Reader header (pimpl idiom) |
| `be/src/storage/index/s2/s2_point_index_reader.cpp` | Loads SoA `cell_ids[]`/`row_ids[]` from `.s2pi` (v2 or v3) via `FileSystem::CreateSharedFromString`; validates file_size > 0 and num_indexed sanity bound; queries via prefetch-aware binary search with sorted covering cells, cell_id==0 guard, AVX2 SIMD inner scan, leaf-cell fast path, and bitset-based result collection |
| `be/src/storage/index/s2/s2_point_index_core.h` | `S2IndexEntry` struct, `S2IndexSoA` struct, S2 index constants (`S2PI_MAGIC`, `S2PI_VERSION_V2/V3`) |
| `be/src/storage/index/s2/s2_point_index_core.cpp` | S2PointIndex wrapper: create/destroy, add points, extract sorted entries |
| `be/src/storage/index/s2/s2_index_filter.h` | Static utility: `compute_covering()`, `compute_bbox()`, `compute_covering_and_bbox()`; `GeoBBox` and `S2CoveringAndBBox` structs |
| `be/src/storage/index/s2/s2_index_filter.cpp` | Uses `S2RegionCoverer` (max_cells=30, max_level=20) on WKT; supports both standard WKT (polygon via `S2Polygon`) and CIRCLE WKT (`"CIRCLE ((<lng> <lat>), <radius>)"` via `S2Cap`) with locale-independent `std::from_chars` parsing; combined method parses WKT once for both covering and bbox |
| `be/src/storage/index/s2/spatial_search_option.h` | `SpatialSearchOption` struct with single `std::call_once` lazy-caching both covering and bbox from one WKT parse |

### Backend (BE) — Modified Files

| File | Change |
|------|--------|
| `be/src/storage/tablet_index.cpp` | `TIndexType::S2 → IndexType::S2` conversion |
| `be/src/storage/metadata_util.cpp` | S2 index in `convert_t_schema_to_pb_schema()` |
| `be/src/storage/schema_change_utils.cpp` | Detect S2 index add/remove for schema change |
| `be/src/storage/index/index_descriptor.h` | `s2_point_index_file_path()` returning `.s2pi` extension |
| `be/src/storage/rowset/column_writer.h` | `need_s2_index` flag, `write_s2_index()` method, `_s2_index_writer` member |
| `be/src/storage/rowset/column_writer.cpp` | Init S2 writer, feed data via `INDEX_ADD_VALUES`/`INDEX_ADD_NULLS` |
| `be/src/storage/rowset/segment_writer.cpp` | Set `need_s2_index`, compute `.s2pi` path, call `write_s2_index()` |
| `be/src/storage/rowset/segment.h` | `get_s2_index_reader(int64_t index_id, ...)` method, `mutable _s2_index_mutex`, `_s2_index_readers` cache (`int64_t` keys), `_s2_index_open_failures` cache |
| `be/src/storage/rowset/segment.cpp` | Implements `get_s2_index_reader()` — mutex-guarded get-or-load cache with open-failure caching, `_s2_index_mem_usage()` |
| `be/src/storage/rowset/segment_iterator.cpp` | `_init_s2_index()` with warning log on reader open failure, `_get_row_ranges_by_s2_index()` with bitset-based row collection, bitset-to-SparseRange conversion, selectivity fallback, `S2IndexContext` |
| `be/src/storage/rowset/rowset.cpp` | Handle `.s2pi` in `remove()` and `link_files_to()` |
| `be/src/storage/tablet_reader_params.h` | `use_s2_index`, `spatial_search_option` fields |
| `be/src/storage/rowset/rowset_options.h` | `use_s2_index`, `spatial_search_option` fields |
| `be/src/storage/rowset/segment_options.h` | `use_s2_index`, `spatial_search_option` fields |
| `be/src/storage/olap_common.h` | `rows_s2_index_filtered`, `get_row_ranges_by_s2_index_timer` stats |
| `be/src/exec/pipeline/scan/olap_chunk_source.cpp` | Reads `TSpatialSearchOptions` from Thrift, creates `SpatialSearchOption` |
| `be/src/storage/CMakeLists.txt` | Added S2 `.cpp` files to `STORAGE_FILES` |

### Tests

| File | Purpose |
|------|---------|
| `be/test/storage/index/s2/s2_point_index_test.cpp` | Writer/reader roundtrip, query correctness, checksum, bbox, covering |
| `be/test/storage/rowset/binary_plain_page_test.cpp` | Fragmented `SparseRange` decode regression coverage for `TYPE_VARCHAR` and `TYPE_VARBINARY` |
| `be/test/CMakeLists.txt` | Test registration |
| `fe/fe-core/src/test/java/.../S2IndexTest.java` | EXPLAIN output, bbox predicate injection, feature flag, VARCHAR/VARBINARY/VARCHAR(255) column types, geometry constructor aliases |

## .s2pi File Format (v3)

The S2 point index is stored per-segment in a `.s2pi` file alongside the segment data.
The writer produces v3 (SoA) format; the reader accepts both v2 and v3.

```
┌──────────────────────────────────────────────┐
│ Header (48 bytes)                            │
│   magic       : uint32 (0x53325049 = "S2PI") │
│   version     : uint32 (3)                   │
│   num_rows    : uint32                       │
│   num_indexed : uint32                       │
│   min_lat     : double                       │
│   max_lat     : double                       │
│   min_lng     : double                       │
│   max_lng     : double                       │
├──────────────────────────────────────────────┤
│ Cell IDs (8 bytes × num_indexed)             │
│   cell_id : uint64  (S2CellId, sorted)       │
├──────────────────────────────────────────────┤
│ Row IDs (4 bytes × num_indexed)              │
│   row_id  : uint32  (parallel to cell_ids)   │
├──────────────────────────────────────────────┤
│ Footer (4 bytes)                             │
│   checksum : uint32 (CRC32C of header+data) │
└──────────────────────────────────────────────┘
```

File size = 48 + 12 × num_indexed + 4 bytes (same total as v2).

The v3 format uses a Structure-of-Arrays (SoA) layout: cell_ids and row_ids are
stored in separate contiguous blocks instead of interleaved. This enables:
- **Better cache utilization**: binary search only touches cell_ids (8 per cache line
  vs ~5 with AoS), reducing cache misses during O(log n) lookups.
- **Direct-to-vector I/O**: cell_ids and row_ids are read directly into their target
  vectors via two `memcpy` calls, avoiding an intermediate full-file buffer.
- **AVX2 SIMD scanning**: the contiguous cell_ids array allows comparing 4 values per
  cycle using `_mm256_cmpgt_epi64`.

The reader also loads v2 files (AoS interleaved format) by splitting entries into
SoA at load time.

**v2 → v3 migration**: The v2 format stored `(cell_id, row_id)` interleaved at 12
bytes per entry. v3 separates them into two blocks. The reader transparently handles
both formats. Existing v2 `.s2pi` files remain readable without re-ingestion; new
segments are written in v3 format.

**v1 → v2 migration**: The v1 format stored `(x, y, z, row_id)` at 28 bytes per entry
and required rebuilding an `S2PointIndex` B-tree on every read (O(n log n)). v2+
stores cell_ids at 12 bytes per entry. Existing v1 files are incompatible.

## Query Optimization Pipeline

Given a query:
```sql
SELECT * FROM t
WHERE ST_Contains(ST_GeomFromText('POLYGON((121 31, 122 31, 122 32, 121 32, 121 31))'), location);
```

### Step 1: FE Optimizer — RewriteToSpatialPlanRule

1. **Collect all ST_Contains predicates**: Recursively traverses the predicate tree and
   collects ALL `ST_Contains` calls (not just the first one). This handles multi-predicate
   queries like `WHERE st_contains(poly, non_indexed_col) AND st_contains(poly, indexed_col)` —
   the rule tries each predicate until it finds one matching an S2-indexed column.
2. **Pattern match**: For each collected `ST_Contains(<geometry_constructor>('WKT'), <column>)`:
   Recognized geometry constructors: `ST_GeomFromText`, `ST_GeometryFromText`, `ST_Polygon`,
   `ST_PolyFromText`, `ST_PolygonFromText`, `ST_LineFromText`, `ST_LineStringFromText`. Additionally,
   `ST_Circle(lng, lat, radius)` is recognized: the three constant numeric arguments are
   extracted and formatted as `"CIRCLE ((<lng> <lat>), <radius>)"` WKT for BE processing.
   The rule unwraps nested `CastOperator` chains (via `while` loop) on the geometry constructor
   argument, its WKT child, and the column reference, handling multi-level implicit casts
   introduced by type coercion (e.g., VARBINARY columns). As a fallback for constant-folded
   expressions, a bare `ConstantOperator` whose string value looks like WKT (starts with
   `POLYGON`, `MULTIPOLYGON`, `LINESTRING`, `POINT`, `CIRCLE`, etc.) is also accepted.
3. **Index verification**: Confirms the column has an S2 index on the table.
4. **Attach options**: Sets `SpatialSearchOptions(enable=true, wkt=..., predicate=st_contains, spatialColumnId=<column unique id>)`
   on the scan operator. The original `ST_Contains` predicate passes through unchanged for exact
   evaluation on candidate rows. Serialized via Thrift to BE. The `toThrift()` method respects
   the instance `enableUseS2Index` field (not hardcoded). `AddDecodeNodeForDictStringRule`
   preserves `spatialSearchOptions` when cloning scan operators for dictionary string optimization.

### Step 2: BE — Segment-Level S2 Index Filtering

For each segment:

1. **Get cached reader**: `Segment::get_s2_index_reader()` returns a cached
   `std::shared_ptr<S2PointIndexReader>`. On first access, the reader is created, the `.s2pi`
   file is read, and the sorted SoA arrays (`cell_ids[]`, `row_ids[]`) are loaded into memory.
   For v3 files, data is read directly into the target vectors (zero intermediate buffer copy).
   Subsequent queries on the same segment reuse the cached reader with no I/O.

2. **Compute covering and bbox** (cached across segments via single `std::call_once`):
   `S2IndexFilter::compute_covering_and_bbox(wkt)` parses the WKT once, then uses
   `S2RegionCoverer` to generate covering `S2CellId`s (controlled by `s2_max_cells` and
   `s2_max_level` session variables, default 30 cells at level ≤ 20) that cover the query
   shape, and the shape's `GetRectBound()` to compute the bounding box. Supports both
   polygon WKT (via `S2Polygon`) and CIRCLE WKT (via `S2Cap`). Both results are cached on
   `SpatialSearchOption` and shared across all segments in the query.

3. **Bbox pruning**: Compares query polygon's bounding box against the segment's stored bbox.
   If no overlap, the entire segment is skipped.

4. **Cell-range query via bitset**: The result vector is cleared first. Invalid cell IDs
   (cell_id == 0) are skipped to prevent unsigned underflow. Covering cells are sorted by
   `range_min` and queried via `query_bitset()`. The method allocates an N-bit bitset (one
   bit per segment row) and sets bits directly for each matching row_id, eliminating the
   O(n log n) sort + O(n) dedup required by the previous vector-based approach. For each
   covering cell:
   - The cell's `[range_min, range_max]` is computed from the S2CellId bit layout.
   - A prefetch-aware binary search finds the start position in the SoA `cell_ids[]`
     array. Each search starts from where the previous cell scan ended (galloping search).
   - **Leaf-cell fast path**: If the cell is at S2 level 30 (`range_min == range_max`),
     a single equality check replaces the scan loop.
   - **AVX2 inner loop** (when available): The forward scan compares 4 cell_ids per
     cycle using `_mm256_cmpgt_epi64` with unsigned-to-signed XOR conversion.
   - **Scalar fallback**: Processes remaining entries one at a time.

5. **Selectivity check**: If the number of candidate row IDs exceeds 30% of the segment's
   rows, the index is skipped and the original scan range is preserved. Fragmenting the scan
   range for a large fraction of rows is slower than a sequential full scan in a column store.

6. **Bitset-to-SparseRange conversion**: The bitset is scanned word-by-word using
   `__builtin_ctzll` (count trailing zeros) to extract set bits. Consecutive set bits are
   merged into contiguous `Range<>` entries. Full words (all 64 bits set) are handled as
   a single range extension. This produces row-level `SparseRange` entries directly from the
   bitset in O(N/64) time.

7. **Intersect**: The S2 range is intersected with the current scan range.
   Only matched row ranges proceed to column reads and exact `ST_Contains` evaluation.

8. **Fragmented sparse decode behavior**: `SegmentIterator` can pass fragmented
   `SparseRange` sets into column reads (especially in predicate late materialization).
   `BinaryPlainPageDecoder<TYPE_VARCHAR>` keeps `append_range()` for contiguous/single-range
   reads, but uses a batched slice collection + single `append_strings()` append for
   multi-range sparse reads (aligned with `TYPE_VARBINARY`) to avoid repeated tiny
   `offsets.resize()` + `memcpy()` overhead.

9. **Column-id guard**: `SegmentIterator::_init_s2_index()` only opens an S2 index whose
   indexed column unique id matches `spatial_column_id` from `TSpatialSearchOptions`.
   This guarantees the spatial predicate is bound to the intended index column.

### Filtering Pipeline (per segment)

```
All rows in segment
    │
    ▼
[Segment bbox pruning]  ← skip entire segment if no spatial overlap
    │
    ▼
[S2 Index: sorted cell-range query → bitset]  ← SIMD + prefetch + leaf fast path
    │
    ▼
[Selectivity check: >30% → skip index]  ← safety net for non-selective queries
    │
    ▼
[Bitset → SparseRange (row-level, O(N/64))]  ← no sort/dedup needed
    │
    ▼
[Intersect with scan range]
    │
    ▼
[ST_Contains exact evaluation]  ← expensive but on few page-aligned ranges
    │
    ▼
Result rows
```

## Parameter Propagation Chain

```
FE:  RewriteToSpatialPlanRule
     → LogicalOlapScanOperator.spatialSearchOptions
     → PhysicalOlapScanOperator.spatialSearchOptions
     → OlapScanNode.spatialSearchOptions
     → OlapScanNode.toThrift() → TSpatialSearchOptions

BE:  OlapChunkSource (reads Thrift)
     → TabletReaderParams.{use_s2_index, spatial_search_option}
     → RowsetReadOptions (tablet_reader.cpp copies fields)
     → SegmentReadOptions (rowset.cpp copies fields)
     → SegmentIterator._init_s2_index() / _get_row_ranges_by_s2_index()
```

## S2 Library Header Conflict

The S2 geometry library headers conflict with StarRocks' `gutil` headers due to overlapping
symbols. The established mitigation pattern is:

1. **`.h` files**: Use the pimpl idiom — forward-declare types, store `std::unique_ptr<Impl>`.
   Never include S2 headers in `.h` files that may be included alongside `gutil` headers.

2. **`.cpp` files**: Include S2 headers **first**, before any StarRocks headers:
   ```cpp
   #include <s2/s2point_index.h>  // S2 headers first
   #include <s2/s2latlng.h>

   #include "geo/geo_types.h"     // StarRocks headers after
   #include "storage/index/s2/s2_point_index_writer.h"
   ```

This pattern is already used by `be/src/geo/geo_types.cpp` for `S2Polygon`, and is followed
consistently across all new S2 index files.

## Configuration

| Parameter | Default | Description |
|-----------|---------|-------------|
| `enable_experimental_s2_index` (FE config) | `false` | Feature gate for S2 index creation and optimizer rule |
| `s2_index_max_cells` (session variable) | `30` | Maximum number of S2 covering cells. Higher values produce tighter coverings (fewer false positives) at the cost of more index lookups. |
| `s2_index_max_level` (session variable) | `20` | Maximum S2 cell level for covering. Higher values allow finer-grained cells, improving precision for small query shapes. |

## Statistics

| Metric | Location | Description |
|--------|----------|-------------|
| `rows_s2_index_filtered` | `OlapReaderStatistics` | Number of rows pruned by S2 index |
| `get_row_ranges_by_s2_index_timer` | `OlapReaderStatistics` | Time spent in S2 index query |
| `S2IndexFilterRows` | `OlapChunkSource` runtime profile (`SegmentInit`) | Per-operator counter exported from `rows_s2_index_filtered` |
| `GetS2RowRangesTime` | `OlapChunkSource` runtime profile (`SegmentInit`) | Per-operator timer exported from `get_row_ranges_by_s2_index_timer` |
