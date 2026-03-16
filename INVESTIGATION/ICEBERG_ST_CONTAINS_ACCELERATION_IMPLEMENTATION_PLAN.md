# Accelerate `ST_CONTAINS` on Iceberg Parquet Point Data

## Summary

Implement a read-path-first optimization for Iceberg Parquet tables whose geometry column is WKB
`POINT` in `VARBINARY`, with the goal of making repeated
`ST_CONTAINS(query_shape, geo_col)` queries much closer to the OLAP S2-index experience on
existing data.

The chosen v1 design is:

- keep the current FE rewrite and exact `ST_CONTAINS` semantics
- add a BE-side external `.s2pi` sidecar index path for Iceberg/Parquet
- allow one-time sidecar build on first read of each data file
- use the sidecar to prune row groups / row ranges before normal geometry decode
- keep the current chunk-level WKB S2 filter as a correctness-preserving fallback

This v1 is explicitly for point data only. Non-point WKB stays on the existing slower path.

## Implementation Changes

### 1. FE and planning behavior

Keep the current Iceberg spatial rewrite as the entrypoint and do not change query syntax.

Behavior:

- Continue to recognize `ST_Contains(<polygon-or-circle>, <iceberg_varbinary_point_column>)`.
- Continue to attach `SpatialSearchOptions` with query WKT, predicate, S2 params, and spatial column name.
- Add no new SQL syntax in v1.
- Do not require table properties, DDL, or user-side index creation.

Planner constraints:

- Enable the optimized external-index path only when the matched Iceberg column type is `VARBINARY`.
- Treat the external-index path as point-only. If the query shape is supported but file contents are not point WKB,
  fall back silently to the current path.

Public/config additions:

- Add a BE config to control build-on-read behavior for external S2 sidecars.
  - Default: enabled
- Add a BE config to control whether sidecars are query-only cache artifacts or also persisted across restarts in the
  existing sidecar cache dir.
  - Default: persisted in the configured sidecar cache dir
- Reuse existing sidecar cache size/dir configs as the storage location for the feature.

### 2. BE sidecar index path for Iceberg Parquet

Use the existing sidecar manager as the primary acceleration path for Iceberg.

Behavior:

- On scanner open for a Parquet data file with active Iceberg spatial search options:
  - compute query covering and bbox once from `SpatialSearchOption`
  - derive a stable cache key from data file path + file length
  - try to load a cached `.s2pi` sidecar via `S2SidecarIndexManager`
- On cache hit:
  - open the reader
  - use reader bbox overlap to reject the file immediately if the query bbox cannot overlap the indexed file bbox
  - query the sidecar using covering cells to obtain candidate row ids or row ranges
  - push those row ranges into the Parquet scan path before normal row materialization
- On cache miss:
  - perform a one-time build pass over the geometry column only
  - decode WKB points, produce S2 cell ids and file bbox, and write the `.s2pi`
  - reopen the sidecar reader and continue with the indexed scan
  - if build fails, record failure for the file and fall back to the current scan path for that query

Design decisions:

- Sidecars are built per Parquet data file, not per Iceberg table and not per row group.
- The sidecar payload stores enough to answer "which rows might satisfy this covering?" and to answer file-level bbox
  overlap.
- The sidecar reader returns row-id candidates that are converted into scan ranges suitable for the Parquet reader.
- The implementation must not change query correctness. The sidecar path is only a coarse prefilter; exact
  `ST_CONTAINS` still runs on survivors.

Failure behavior:

- If sidecar open/build/read fails, log at warning level once per file key and fall back to the current path.
- If a row's WKB is invalid or not a point during sidecar build, exclude it from the sidecar and mark the file as
  partially indexed; the query path must still preserve correctness by running exact predicate evaluation on rows read
  through fallback logic.
- If the file changes and the path+length key changes, rebuild automatically.

### 3. Parquet scan integration

Move pruning earlier than the current chunk-level filter.

Behavior:

- Add an early external-spatial-pruning stage in the Parquet file/group reader flow.
- Use sidecar row-id candidates to prune row groups and row ranges before geometry column decode for most rows.
- Keep the current "force geometry column active" logic only for:
  - sidecar build pass
  - sidecar-miss fallback
  - residual chunk-level filter fallback
- Once sidecar row pruning is active, avoid eager geometry decode for rows already excluded by sidecar lookup.

Implementation constraints:

- The sidecar path must integrate with the existing `HdfsScanner` / Parquet reader flow rather than creating a
  parallel scanner type.
- The indexed path must preserve late materialization for non-geometry columns.
- The residual chunk-level `_apply_s2_cell_filter()` remains enabled as a fallback safety net, but it should run only
  on rows not already eliminated earlier.

### 4. Scope limits for v1

Included:

- Iceberg tables on Parquet
- `ST_CONTAINS`
- query shapes already recognized by the current FE rewrite
- WKB `POINT` in `VARBINARY`
- existing data files, with build-on-read sidecar creation

Excluded:

- general WKB geometry indexing
- write-path spatial clustering
- mandatory table rewrite / reingest
- new user-visible DDL
- GeoParquet metadata-only redesign as the main path
- non-Parquet external formats

## Interfaces and Observability

### New/updated runtime interfaces

Add BE-side scanner plumbing to carry:

- "external S2 sidecar enabled" flag
- optional sidecar reader handle
- optional candidate row/range set for the current file

Add sidecar manager APIs as needed so the scanner can:

- `get_cached(file_path, file_length)`
- `build_and_cache(file_path, file_length, soa, bbox)`
- distinguish cache miss vs build failure vs open failure

### New metrics / profile counters

Add profile counters for the Iceberg connector scan path:

- `ExternalS2SidecarHitFiles`
- `ExternalS2SidecarMissFiles`
- `ExternalS2SidecarBuildTime`
- `ExternalS2SidecarQueryTime`
- `ExternalS2SidecarPrunedRowGroups`
- `ExternalS2SidecarPrunedRows`
- `ExternalS2SidecarFallbackFiles`

Acceptance-oriented profile expectation:

- for repeated queries on the same files, `ExternalS2SidecarHitFiles > 0`
- `FilteredRowGroups` or equivalent row pruning counters increase from zero on selective queries
- `RawRowsRead` drops materially versus the current path on the same dataset/query

## Test Plan

### FE tests

- Existing Iceberg spatial rewrite tests remain green.
- Add tests confirming the optimized path is still only chosen for supported Iceberg `VARBINARY` spatial columns.
- Add tests confirming unsupported/non-point cases keep `S2INDEX: ON` planning if appropriate but do not require
  indexed execution success.

### BE unit tests

- Sidecar manager:
  - cache miss
  - build and reopen
  - cache hit
  - invalidation by file length change
- Sidecar build from WKB points:
  - valid little-endian and big-endian points
  - mixed invalid rows
  - bbox correctness
  - candidate row-id correctness for a simple polygon/circle covering
- Query path:
  - sidecar hit prunes rows before fallback filter
  - build failure falls back cleanly
  - unsupported geometry rows preserve correctness via fallback behavior

### End-to-end tests

Run against an Iceberg Parquet dataset similar to `demo.nyc.1M_table`:

- `ST_CONTAINS` with S2 disabled: baseline profile
- first query with S2 enabled: sidecar build path
- second identical query with S2 enabled: sidecar hit path

Required assertions:

- results are identical across disabled, first-build, and cached-hit runs
- second S2-enabled run shows lower `RawRowsRead` than baseline
- second S2-enabled run shows non-zero sidecar hit counters
- selective queries show earlier pruning than the current implementation
- non-selective queries do not regress correctness and may bypass index use if selectivity is too high

### Performance acceptance

Use one representative large existing Iceberg dataset and define success as:

- repeated selective `ST_CONTAINS` queries are materially faster than the current Iceberg path
- the profile shows earlier pruning, not only lower exact-predicate time
- the speedup comes from reduced rows scanned / read, not just extra filtering work after scan

## Assumptions and Defaults

- Geometry column contents are WKB `POINT`; other geometry types are out of scope for v1 and use fallback.
- Existing Iceberg Parquet files do not need to be rewritten.
- One-time build-on-read of `.s2pi` sidecars is allowed and is the default strategy.
- Exact `ST_CONTAINS` remains the source of truth; all new index behavior is coarse pruning only.
- The sidecar cache directory and max-bytes behavior use the existing external S2 sidecar cache settings.
- If a future v2 is needed, the next step after this plan is write-path spatial clustering or persisted metadata
  pruning, not replacing the sidecar design in v1.
