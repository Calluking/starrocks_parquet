# Iceberg Parquet Geo Optimization Plan

## Goal

Improve geospatial query performance on Iceberg tables backed by Parquet so the speedup is closer
to what this fork already achieves on OLAP tables with the built-in S2 point index.

## Current Situation

### OLAP path

The OLAP implementation is fast because it uses a real persisted S2 index:

- points are indexed at write time
- `.s2pi` files are stored alongside segment data
- queries use the index before normal scan work
- row ranges are narrowed early, reducing I/O and geometry evaluation cost

Relevant code paths include:

- `be/src/exec/pipeline/scan/olap_chunk_source.cpp`
- `be/src/storage/rowset/segment_iterator.cpp`
- `be/src/storage/index/s2/s2_point_index_reader.cpp`

### Iceberg Parquet path

The Iceberg Parquet implementation currently works more like a scan-time prefilter:

- FE detects `ST_Contains(...)`
- BE receives `spatial_search_options`
- Parquet geometry column is forced active
- rows are read into chunks first
- WKB points are decoded row by row
- S2 covering is applied after chunk materialization

Relevant code paths include:

- `fe/fe-core/src/main/java/com/starrocks/sql/optimizer/rule/transformation/RewriteToSpatialPlanRuleForIceberg.java`
- `be/src/connector/hive_connector.cpp`
- `be/src/exec/hdfs_scanner/hdfs_scanner.cpp`
- `be/src/formats/parquet/file_reader.cpp`
- `be/src/formats/parquet/group_reader.cpp`

This means Iceberg still pays much of the cost for:

- file open
- Parquet footer access
- row-group reads
- page decompression
- geometry column decode

before the spatial filter removes rows.

## Research Summary

The literature and ecosystem guidance are consistent: geospatial acceleration on Parquet works best
when data is pruned before full decode.

### 1. Early pruning matters more than fast exact geometry checks

The paper *Spatial Parquet: A Physical Data Layout for Spatial Queries* reports very large speedups
when a spatial layout helps skip irrelevant parts of data early.

Link:

- https://arxiv.org/abs/2209.02158

### 2. GeoParquet favors metadata-driven pruning

The GeoParquet spec emphasizes geometry metadata and bbox-oriented representations that can be used
by readers for efficient filtering.

Link:

- https://geoparquet.org/releases/v1.1.0/

### 3. Sedona uses file-level bbox pushdown

Apache Sedona documents file pruning for GeoParquet using bbox metadata, showing that practical
lakehouse spatial performance starts with eliminating files before scan.

Link:

- https://sedona.apache.org/latest/api/sql/Optimizer/

### 4. Spatial clustering improves row-group pruning

Wherobots' GeoParquet writeup highlights the importance of storing spatially nearby records close
together so row-group stats and bbox pruning remain selective.

Link:

- https://wherobots.com/blog/overture-maps-data-cloud-native-geoparquet-apache-sedona/

### 5. Iceberg needs spatial metadata, not only row filters

GeoIceberg is still evolving, but the direction is clear: manifest/file-level geospatial summaries
and spatial partitioning are key to making Iceberg spatial queries fast.

Link:

- https://geoiceberg.org/

## Why Iceberg Is Not Improving Much Today

The current Iceberg Parquet path in this repo is fundamentally later in the pipeline than OLAP.

### OLAP

OLAP can prune using a stored S2 index before normal scan work. That avoids much of the read and
decode cost entirely.

### Iceberg

Iceberg currently:

- reads the Parquet chunk first
- decodes WKB from `VARBINARY`
- filters rows after read

So the optimization mostly reduces:

- exact `ST_Contains` calls on rejected rows

but does not sufficiently reduce:

- Parquet scan I/O
- decompression
- materialization cost
- WKB decode cost

That is why the observed improvement is modest.

## Optimization Strategy

The main principle is:

> Move spatial pruning earlier in the Iceberg Parquet pipeline.

## Phase 1: File-Level Spatial Pruning

### What to build

Add file-level bbox pruning for Iceberg data files.

Possible sources:

- GeoParquet top-level bbox metadata
- Iceberg file metadata or manifest summaries
- side metadata generated during ingestion

### How it works

For a query shape:

1. compute query bbox
2. compare with each file bbox
3. skip files whose bbox cannot overlap the query region

### Why it should work

This avoids:

- opening irrelevant files
- reading footers for deeper scan planning
- row-group/page reads
- geometry decode for skipped files

This is the highest-value improvement because it reduces the largest cost first.

## Phase 2: Row-Group Spatial Pruning

### What to build

Add row-group level pruning using bbox stats.

For point geometries, a simple representation is enough:

- `minx`
- `maxx`
- `miny`
- `maxy`

For points:

- `minx = maxx = x`
- `miny = maxy = y`

These can be stored directly or derived into helper columns whose min/max Parquet statistics become
usable for row-group pruning.

### Why it should work

Parquet already exposes row-group min/max stats efficiently. If geometry data is represented in a
bbox-friendly way, the reader can reject whole row groups before row decode.

This is much cheaper than decoding every WKB point and then filtering in `HdfsScanner`.

## Phase 3: Spatial Clustering During Write or Compaction

### What to build

Cluster Iceberg data by a spatial key at write time, such as:

- S2 cell id
- geohash
- Hilbert / Z-order key

### Why it should work

Without clustering, file and row-group bbox ranges become too broad, reducing pruning power.

With clustering:

- nearby points land together
- file bbox becomes tighter
- row-group stats become more selective
- later pruning phases become much more effective

This is one of the strongest practical multipliers for Parquet spatial performance.

## Phase 4: External Sidecar S2 Index

### What to build

Wire the existing sidecar S2 index infrastructure into the Iceberg scan path.

Existing code already present:

- `be/src/storage/index/s2/s2_sidecar_index_manager.h`
- `be/src/storage/index/s2/s2_sidecar_index_manager.cpp`

### Target behavior

For each external Parquet file or row group:

1. build or load a `.s2pi` sidecar
2. query it using the S2 covering
3. derive candidate row ranges
4. push those ranges into the Parquet reader before full geometry decode

### Why it should work

This is the closest equivalent to the OLAP fast path.

Instead of filtering rows only after chunk creation, Iceberg would gain a true external spatial
index that can narrow read work much earlier.

### Why it is not first

This is likely the highest engineering cost item. File pruning and row-group pruning should come
first because they are simpler and can already provide visible wins.

## Phase 5: Keep the Current Chunk-Level S2 Filter as Fallback

### What to keep

Retain the current logic in:

- `be/src/exec/hdfs_scanner/hdfs_scanner.cpp`

especially:

- eager activation of the geometry column
- WKB point decode
- `S2IndexFilter::point_in_covering(...)`

### Why it still matters

Even after earlier pruning is added, this remains a safe coarse filter for the surviving rows.
It should become the final fallback layer rather than the primary acceleration mechanism.

## Recommended Order

1. File-level bbox pruning
2. Row-group bbox pruning
3. Spatial clustering on write/compaction
4. Sidecar `.s2pi` integration
5. Retain current chunk-level WKB S2 filtering

## Expected Impact

### Short term

File pruning and row-group pruning should reduce:

- file count scanned
- bytes read
- decompression work
- geometry decode volume

These are the costs the current Iceberg implementation does not remove well.

### Medium term

Spatial clustering should improve the selectivity of all metadata-based pruning.

### Long term

A true sidecar S2 index should make Iceberg much closer to the OLAP experience by adding a genuine
pre-read spatial index path.

## Why This Plan Should Work in This Repo

This plan fits the architecture already present in the fork:

- FE already detects spatial predicates on Iceberg
- BE already carries `SpatialSearchOption`
- S2 covering computation already exists
- WKB point decode already exists
- sidecar index manager scaffolding already exists

What is missing is not spatial awareness. What is missing is earlier pruning.

That makes the optimization direction clear:

- do less work before row decode
- do less work before chunk materialization
- eventually use sidecar indexes to approximate the OLAP design

## Bottom Line

The current Iceberg path is working but late.

The OLAP path is fast because it indexes before scan.

To make Iceberg Parquet geo queries much faster, the implementation needs to move from:

- post-read row filtering

to:

- file pruning
- row-group pruning
- spatially clustered layout
- sidecar-backed pre-read indexing

That is the most likely route to turning today's modest Iceberg gains into significant ones.
