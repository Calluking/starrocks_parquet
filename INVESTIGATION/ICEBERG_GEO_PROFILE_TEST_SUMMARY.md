# Iceberg Geo Query Profile Test Summary

## Purpose

Measure where time is spent for an Iceberg Parquet geospatial query in this StarRocks fork, and
verify whether the current Iceberg S2 path is actually avoiding expensive scan work.

## Environment

- FE/MySQL endpoint: `127.0.0.1:9030`
- Catalog: `demo`
- Database: `nyc`
- Table used: `1M_table`
- Geometry column: `geo_data`
- Table type: Iceberg external table

Catalog inspection:

```sql
show catalogs;
set catalog demo;
show databases;
use nyc;
show tables;
desc 1M_table;
```

Confirmed schema:

- `id VARCHAR`
- `geo_data VARBINARY`
- `embedding ARRAY<FLOAT>`

## Query Used

```sql
select count(*)
from 1M_table
where st_contains(
  st_geomfromtext('POLYGON((18 18, -18 18, -18 -18, 18 -18, 18 18))'),
  geo_data
);
```

## What Was Tested

Two variants were profiled:

1. `enable_experimental_s2_index = false`
2. `enable_experimental_s2_index = true`

Profile collection method:

```sql
set enable_profile = true;
show profilelist;
select get_query_profile('<query_id>');
```

## Plan Verification

With `enable_experimental_s2_index = true`, `EXPLAIN VERBOSE` showed:

```text
IcebergScanNode
  S2INDEX: ON
    Predicate: st_contains
    Query Shape: POLYGON((18 18, -18 18, -18 -18, 18 -18, 18 18))
```

This confirms the Iceberg-specific S2 rewrite path is active in the planner.

## Query Results

The query result was the same in all tested runs:

```text
count(*) = 20555
```

## OLAP Duplicate Used For Comparison

To compare the Iceberg external scan path against the native OLAP S2 index path, the Iceberg data
was copied into an internal OLAP table.

Target table:

- Catalog: `default_catalog`
- Database: `nyc`
- Table: `olap_1m_table`
- Geometry column: `geo_data`
- Table type: OLAP
- Row count: `1,000,000`

Creation / load SQL:

```sql
create database if not exists default_catalog.nyc;

use default_catalog.nyc;

drop table if exists olap_1m_table;

create table olap_1m_table (
  id varchar(16),
  geo_data varbinary,
  embedding array<float>,
  index idx_s2 (geo_data) using S2
)
duplicate key(id)
distributed by hash(id) buckets 8
properties ('replication_num'='1');

insert into olap_1m_table
select cast(id as varchar(16)), geo_data, embedding
from demo.nyc.`1M_table`;
```

With `enable_experimental_s2_index = true`, `EXPLAIN VERBOSE` showed:

```text
OlapScanNode
  S2INDEX: ON
    Predicate: st_contains
    Query Shape: POLYGON((18 18, -18 18, -18 -18, 18 -18, 18 18))
```

This confirms the native OLAP S2 index path is active for the duplicated table.

## Profile Results

### Run A: S2 disabled

- Query ID: `019cf4bf-c07b-711f-a86f-de951910af87`
- Total profile time: `2s493ms`
- QueryExecutionWallTime: `570.492ms`
- QueryCumulativeScanTime: `391.845ms`

Important scan-side metrics:

- `resultDataFiles = 10`
- `skippedDataFiles = 0`
- `ScanRanges = 20`
- `TotalRowGroups = 20`
- `FilteredRowGroups = 0`
- `RawRowsRead = 1,000,000`

Selected operator metrics:

- `ICEBERG.getScanFiles`: about `376ms`
- `CONNECTOR_SCAN -> IOTaskExecTime`: about `171.398ms`
- `ExprFilterTime`: about `55.657ms`
- `GroupChunkRead`: about `102.353ms`
- `OpenFile`: about `66.366ms`
- `ReaderInit`: about `62.850ms`

### Run B: S2 enabled

- Query ID: `019cf4bf-c07d-7eb1-8862-cc0862d98110`
- Total profile time: `2s511ms`
- QueryExecutionWallTime: `576.516ms`
- QueryCumulativeScanTime: `410.985ms`

Important scan-side metrics:

- `resultDataFiles = 10`
- `skippedDataFiles = 0`
- `ScanRanges = 20`
- `TotalRowGroups = 20`
- `FilteredRowGroups = 0`
- `RawRowsRead = 1,000,000`

Selected operator metrics:

- `ICEBERG.getScanFiles`: about `374ms`
- `CONNECTOR_SCAN -> IOTaskExecTime`: about `186.223ms`
- `ExprFilterTime`: about `48.340ms`
- `GroupChunkRead`: about `109.524ms`
- `OpenFile`: about `73.201ms`
- `ReaderInit`: about `68.143ms`

## OLAP Profile Results

### Run C: OLAP S2 disabled

- Query ID: `019cf4bf-c06e-7311-9e13-23f46c096b9b`
- Total profile time: `294ms`
- QueryExecutionWallTime: `221.010ms`
- QueryCumulativeScanTime: `178.863ms`

Important scan-side metrics:

- `RawRowsRead = 1,000,000`
- `BytesRead = 29.564 MB`
- `IOTaskExecTime = 79.710ms`
- `PredFilter = 66.791ms`
- `S2IndexFilterRows = 0`

### Run D: OLAP S2 enabled

- Query ID: `019cf4bf-e792-70f8-91ad-05ca3d1fc324`
- Total profile time: `58ms`
- QueryExecutionWallTime: `30.891ms`
- QueryCumulativeScanTime: `12.067ms`

Important scan-side metrics:

- `RawRowsRead = 28,600`
- `BytesRead = 865.820 KB`
- `IOTaskExecTime = 4.204ms`
- `GetS2RowRangesTime = 1.022ms`
- `S2IndexFilterRows = 971,400`

### What the OLAP comparison shows

The OLAP table behaves very differently from the Iceberg table:

- the OLAP S2 path eliminates scan work early
- `RawRowsRead` drops from `1,000,000` to `28,600`
- `BytesRead` drops from `29.564 MB` to `865.820 KB`
- `QueryExecutionWallTime` drops from `221.010ms` to `30.891ms`

The decisive signal is the execution-side collapse in scan work and wall time inside the BE.

## Main Observations

### 1. No file pruning happened

Both runs showed:

- `skippedDataFiles = 0`

That means the Iceberg path did not eliminate any of the 10 data files before scan.

### 2. No row-group pruning happened

Both runs showed:

- `FilteredRowGroups = 0`
- `TotalRowGroups = 20`

So all row groups were still considered by the scan path.

### 3. The scan still touched all scan ranges

Both runs showed:

- `ScanRanges = 20`

This means the query still went through the full set of scheduled external scan ranges.

### 4. The Iceberg S2 path did not behave like a true pre-read index

Even with `S2INDEX: ON`, the profile does not show early elimination of files or row groups.
Instead, it shows scan work still happening broadly across the dataset.

### 5. The S2-enabled Iceberg run was not faster in this test

In the measured runs:

- S2 disabled: `570.492ms`
- S2 enabled: `576.516ms`

This suggests the current Iceberg S2 path adds extra filtering work, but does not yet save enough
I/O or decode work to offset that overhead.

## Interpretation

The tested Iceberg implementation is currently a scan-time spatial prefilter, not a true storage-
level spatial index.

The evidence is:

- no skipped files
- no filtered row groups
- all scan ranges still processed
- substantial time still spent in scan-related operators

This matches the source code behavior in `be/src/exec/hdfs_scanner/hdfs_scanner.cpp`, where the
Iceberg S2 logic runs after chunks have already been read and materialized.

## Refined Conclusion

The claim that Iceberg still pays most of the expensive scan cost is supported by the runtime
profile, with one refinement:

- `file open`: yes, measurable
- `row-group reads`: yes
- `scan / chunk read`: yes
- `predicate / spatial filter work`: yes
- `Parquet footer access`: yes

So the most accurate conclusion is:

> The current Iceberg S2 path is slow mainly because it does not prune files or row groups early.
> It still performs broad scan work, then applies spatial filtering too late in the pipeline.

## Bottom Line

This test justifies the statement that Iceberg geo queries in the current implementation still pay
much of the scan cost before the spatial filter becomes effective.

The strongest proof is not any single timer, but the structural evidence in the profile:

- `skippedDataFiles = 0`
- `FilteredRowGroups = 0`
- `ScanRanges = 20`

That is why the Iceberg path does not show OLAP-like speedups yet.

By contrast, the duplicated OLAP table does show the expected native-index behavior:

- `RawRowsRead = 28,600` with S2 enabled
- `BytesRead = 865.820 KB` with S2 enabled
- `QueryExecutionWallTime` drops from about `221ms` to about `31ms`

So the new comparison strengthens the original conclusion:

> The current Iceberg S2 implementation is still a late scan-time prefilter, while the OLAP table
> benefits from a true early-pruning S2 index path.
