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

#pragma once

#include "exec/hdfs_scanner/hdfs_scanner.h"

namespace starrocks {
namespace parquet {
class FileReader;
}

class S2PointIndexReader;

class HdfsParquetScanner final : public HdfsScanner {
public:
    HdfsParquetScanner() : _skip_rows_ctx(std::make_shared<SkipRowsContext>()){};
    ~HdfsParquetScanner() override = default;

    Status do_open(RuntimeState* runtime_state) override;
    void do_close(RuntimeState* runtime_state) noexcept override;
    Status do_get_next(RuntimeState* runtime_state, ChunkPtr* chunk) override;
    Status do_init(RuntimeState* runtime_state, const HdfsScannerParams& scanner_params) override;
    void do_update_counter(HdfsScanProfile* profile) override;

private:
    bool _can_use_external_s2_sidecar() const;
    Status _prepare_external_s2_sidecar(RuntimeState* runtime_state);
    StatusOr<std::shared_ptr<S2PointIndexReader>> _build_external_s2_sidecar(RuntimeState* runtime_state);
    Status _install_external_s2_pruning(const std::shared_ptr<S2PointIndexReader>& sidecar_reader);

    std::shared_ptr<parquet::FileReader> _reader = nullptr;
    SkipRowsContextPtr _skip_rows_ctx;
    bool _no_data_by_external_s2_sidecar = false;
};

} // namespace starrocks
