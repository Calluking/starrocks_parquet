# Iceberg External S2 Sidecar Index vs Previous Paths

## Scope

This note compares three paths in this StarRocks fork:

1. Previous Iceberg path: planner rewrite + scan-time chunk filter on external Parquet data
2. Newly implemented Iceberg path: external `.s2pi` sidecar index for Iceberg Parquet point data
3. Existing OLAP path: native persisted S2 point index on internal OLAP storage

It also records the focused FE / BE test commands used for the new implementation.

## Short Comparison

| Path | Storage | Index form | Pruning timing | Runtime status in this session |
|---|---|---|---|---|
| Previous Iceberg path | Iceberg + Parquet | No persisted external index | Late, after chunk materialization | Measured on running cluster |
| New Iceberg sidecar path | Iceberg + Parquet | External `.s2pi` sidecar built per Parquet file | Earlier, before normal row materialization | Implemented in code; runtime not measured on a restarted cluster in this session |
| OLAP S2 path | Internal OLAP | Native persisted S2 index | Early, before normal segment row reads | Measured on running cluster |

## Previous Iceberg Path

What it does:

- FE rewrites `ST_Contains(...)`
- BE forces the geometry column active
- Parquet rows are read into chunks
- WKB points are decoded row by row
- S2 covering is applied after chunk materialization

Observed runtime behavior from the profile summary:

- `skippedDataFiles = 0`
- `FilteredRowGroups = 0`
- `ScanRanges = 20`
- no early file pruning
- no early row-group pruning

Representative nonzero-hit run using:

```sql
POLYGON((18 18, -18 18, -18 -18, 18 -18, 18 18))
```

Iceberg results:

- S2 disabled:
  - `QueryExecutionWallTime = 570.492ms`
  - `QueryCumulativeScanTime = 391.845ms`
  - `RawRowsRead = 1,000,000`
- S2 enabled:
  - `QueryExecutionWallTime = 576.516ms`
  - `QueryCumulativeScanTime = 410.985ms`
  - `RawRowsRead = 1,000,000`

Interpretation:

- The previous Iceberg path behaves like a late scan-time prefilter.
- It preserves correctness, but it does not materially reduce scan work.

## Newly Implemented Iceberg Sidecar Path

What was implemented in code:

- build / reuse per-file `.s2pi` sidecars for Iceberg Parquet files
- use the sidecar before normal Parquet row materialization
- convert sidecar hits into skip-row pruning
- skip fully pruned row groups earlier in the Parquet reader
- keep the old chunk-level S2 filter as fallback

Key code points:

- `be/src/exec/hdfs_scanner/hdfs_scanner_parquet.cpp`
- `be/src/formats/parquet/file_reader.cpp`
- `be/src/storage/index/s2/s2_sidecar_index_manager.cpp`
- `be/src/storage/index/s2/s2_index_filter.cpp`

New runtime/profile counters added:

- `ExternalS2SidecarHitFiles`
- `ExternalS2SidecarMissFiles`
- `ExternalS2SidecarBuildTime`
- `ExternalS2SidecarQueryTime`
- `ExternalS2SidecarPrunedRowGroups`
- `ExternalS2SidecarPrunedRows`
- `ExternalS2SidecarFallbackFiles`

Expected difference from the previous Iceberg path:

- row pruning should happen before normal row decode for cache-hit files
- fully skipped row groups can now be eliminated in the Parquet reader
- repeated selective queries should benefit most

Important limitation for this session:

- The running cluster used for the SQL profile measurements was not restarted onto the newly built BE/FE binaries during this session.
- So the live SQL profiles captured here still represent the previous Iceberg runtime path, not the newly implemented sidecar runtime path.

## Existing OLAP S2 Path

What it does:

- uses the native persisted S2 index
- derives candidate row ranges before normal scan work
- avoids most row reads for selective polygon queries

Measured behavior on the duplicated internal OLAP table with the same polygon:

- S2 disabled:
  - `QueryExecutionWallTime = 221.010ms`
  - `QueryCumulativeScanTime = 178.863ms`
  - `RawRowsRead = 1,000,000`
  - `BytesRead = 29.564 MB`
- S2 enabled:
  - `QueryExecutionWallTime = 30.891ms`
  - `QueryCumulativeScanTime = 12.067ms`
  - `RawRowsRead = 28,600`
  - `BytesRead = 865.820 KB`
  - `GetS2RowRangesTime = 1.022ms`
  - `S2IndexFilterRows = 971,400`

Interpretation:

- OLAP still shows the “gold standard” behavior for this workload.
- The native index cuts scan work sharply before normal data read.

## Focused Test Commands

### FE

Focused FE test command used for the new implementation:

```bash
cd fe && mvn -pl fe-core -am -Dtest=RewriteToSpatialPlanRuleForIcebergTest -DfailIfNoTests=false -Dsurefire.failIfNoSpecifiedTests=false test
```

Status in this session:

- `RewriteToSpatialPlanRuleForIcebergTest` executed successfully
- surefire result:
  - `Tests run: 8`
  - `Failures: 0`
  - `Errors: 0`
  - `Skipped: 0`
- report files:
  - `fe/fe-core/target/surefire-reports/com.starrocks.sql.optimizer.rule.transformation.RewriteToSpatialPlanRuleForIcebergTest.txt`
  - `fe/fe-core/target/surefire-reports/TEST-com.starrocks.sql.optimizer.rule.transformation.RewriteToSpatialPlanRuleForIcebergTest.xml`

### BE

Focused BE verification commands used:

```bash
make -C be/ut_build_ASAN -f src/storage/CMakeFiles/Storage.dir/build.make src/storage/CMakeFiles/Storage.dir/index/s2/s2_sidecar_index_manager.cpp.o
```

```bash
make -C be/ut_build_ASAN -f src/storage/CMakeFiles/Storage.dir/build.make src/storage/CMakeFiles/Storage.dir/index/s2/s2_index_filter.cpp.o
```

```bash
make -C be/ut_build_ASAN -f src/formats/CMakeFiles/Formats.dir/build.make src/formats/CMakeFiles/Formats.dir/parquet/file_reader.cpp.o
```

```bash
make -C be/ut_build_ASAN -f src/exec/CMakeFiles/Exec.dir/build.make src/exec/CMakeFiles/Exec.dir/hdfs_scanner/hdfs_scanner_parquet.cpp.o
```

Status in this session:

- the edited BE implementation objects compiled successfully
- a broader `run-be-ut.sh` invocation for the filtered S2-related suites was started, but it rebuilds a much larger portion of BE than the narrow object checks
- that broader wrapper run did not finish successfully in this session; it failed during backend static library rebuild with:

```text
/bin/ranlib: libCommon.a: error reading thrift_server.cpp.o: file truncated
```

Interpretation:

- this failure happened in the wider BE rebuild path, not in the new S2-sidecar object compiles themselves
- the focused implementation objects for the new feature were already compiled successfully before this wrapper failure

## Bottom Line

Relative to the previous Iceberg path, the new external sidecar index is a real architectural improvement:

- previous Iceberg path: late chunk-level filtering
- new Iceberg path: earlier file-local candidate pruning via sidecar
- OLAP path: still the strongest reference implementation because its index is native and persisted in storage

The live SQL runtime evidence in this session proves:

- previous Iceberg path remains late and expensive
- OLAP path remains early and fast

The new Iceberg sidecar implementation is now present in code and compiled, but it still needs a runtime measurement on a cluster restarted with the new binaries to quantify its actual speedup.
