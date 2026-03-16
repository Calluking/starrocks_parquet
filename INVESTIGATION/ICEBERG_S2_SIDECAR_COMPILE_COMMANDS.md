# Iceberg S2 Sidecar Compile Commands

This note records the compile and verification commands run after the code changes for the Iceberg Parquet external S2 sidecar work.

## Changed Files and Corresponding Commands

### 1. `be/src/storage/index/s2/s2_sidecar_index_manager.h`
### 2. `be/src/storage/index/s2/s2_sidecar_index_manager.cpp`
### 3. `be/test/storage/index/s2/s2_sidecar_index_manager_test.cpp`

Primary compile command used for the implementation file:

```bash
make -C be/ut_build_ASAN -f src/storage/CMakeFiles/Storage.dir/build.make src/storage/CMakeFiles/Storage.dir/index/s2/s2_sidecar_index_manager.cpp.o
```

Related broader BE verification command attempted earlier:

```bash
./run-be-ut.sh --build-target s2_sidecar_index_manager_test --module s2_sidecar_index_manager_test --without-java-ext
```

Notes:
- The narrow object compile succeeded.
- The `run-be-ut.sh` target name above was not available in this repo build and did not provide the final verification result.

### 4. `be/src/storage/index/s2/s2_index_filter.h`
### 5. `be/src/storage/index/s2/s2_index_filter.cpp`

Primary compile command:

```bash
make -C be/ut_build_ASAN -f src/storage/CMakeFiles/Storage.dir/build.make src/storage/CMakeFiles/Storage.dir/index/s2/s2_index_filter.cpp.o
```

Notes:
- This was added after introducing `point_cell_id(...)` to avoid direct S2 header inclusion in the scanner path.
- The object compile succeeded.

### 6. `be/src/formats/parquet/file_reader.cpp`

Primary compile command:

```bash
make -C be/ut_build_ASAN -f src/formats/CMakeFiles/Formats.dir/build.make src/formats/CMakeFiles/Formats.dir/parquet/file_reader.cpp.o
```

Notes:
- This object compile succeeded.

### 7. `be/src/exec/hdfs_scanner/hdfs_scanner.h`
### 8. `be/src/exec/hdfs_scanner/hdfs_scanner_parquet.h`
### 9. `be/src/exec/hdfs_scanner/hdfs_scanner_parquet.cpp`

Primary compile command:

```bash
make -C be/ut_build_ASAN -f src/exec/CMakeFiles/Exec.dir/build.make src/exec/CMakeFiles/Exec.dir/hdfs_scanner/hdfs_scanner_parquet.cpp.o
```

Notes:
- This command was rerun multiple times after fixing compile issues.
- Final object compile succeeded.

### 10. `be/src/common/config.h`

This header was verified through the BE object compiles that include common config transitively, especially:

```bash
make -C be/ut_build_ASAN -f src/storage/CMakeFiles/Storage.dir/build.make src/storage/CMakeFiles/Storage.dir/index/s2/s2_sidecar_index_manager.cpp.o
```

and

```bash
make -C be/ut_build_ASAN -f src/exec/CMakeFiles/Exec.dir/build.make src/exec/CMakeFiles/Exec.dir/hdfs_scanner/hdfs_scanner_parquet.cpp.o
```

## Documentation Files Updated

### 11. `docs/en/administration/management/BE_configuration.md`
### 12. `docs/zh/administration/management/BE_configuration.md`

No direct compile command applies. These were validated only by file edit review.

## FE Verification Commands

No FE source files were changed in this implementation pass, but FE verification commands were run because the overall feature touches existing FE planning behavior.

Commands run:

```bash
mvn -pl fe/fe-core -Dtest=RewriteToSpatialPlanRuleForIcebergTest test
```

```bash
cd fe && mvn -pl fe-core -Dtest=RewriteToSpatialPlanRuleForIcebergTest test
```

```bash
cd fe && mvn -pl fe-core -Dtest=RewriteToSpatialPlanRuleForIcebergTest test -q
```

Current status:
- BE object compilation for the changed implementation files succeeded.
- FE Maven verification is still unresolved/stuck and has not yet produced a final test report.

## Broader Build Command Attempted

This broader BE build command was also used during verification:

```bash
cmake --build be/ut_build_ASAN --target Exec Formats Storage Connector -j2
```

It was useful for warming the build graph, but the decisive results came from the narrower object compiles listed above.
