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

#include "exec/hdfs_scanner/hdfs_scanner_parquet.h"

#include <algorithm>
#include <roaring/roaring64.h>

#include "column/binary_column.h"
#include "column/nullable_column.h"
#include "common/config.h"
#include "common/runtime_profile.h"
#include "connector/deletion_vector/deletion_vector.h"
#include "exec/hdfs_scanner/hdfs_scanner.h"
#include "exec/iceberg/iceberg_delete_builder.h"
#include "exec/paimon/paimon_delete_file_builder.h"
#include "exec/pipeline/fragment_context.h"
#include "formats/parquet/file_reader.h"
#include "storage/chunk_helper.h"
#include "storage/index/s2/s2_index_filter.h"
#include "storage/index/s2/s2_point_index_reader.h"
#include "storage/index/s2/s2_sidecar_index_manager.h"
#include "storage/index/s2/spatial_search_option.h"
#include "storage/index/s2/wkb_point_decoder.h"

namespace starrocks {

static const std::string kParquetProfileSectionPrefix = "Parquet";

namespace {

SlotDescriptor* find_spatial_slot(const HdfsScannerParams& scanner_params) {
    if (scanner_params.spatial_column_name.empty() || scanner_params.tuple_desc == nullptr) {
        return nullptr;
    }
    for (auto* slot : scanner_params.tuple_desc->slots()) {
        if (slot->col_name() == scanner_params.spatial_column_name) {
            return slot;
        }
    }
    return nullptr;
}

bool bitset_contains(const std::vector<uint64_t>& bitset, uint32_t row_id) {
    return (bitset[row_id >> 6] & (1ULL << (row_id & 63))) != 0;
}

} // namespace

Status HdfsParquetScanner::do_init(RuntimeState* runtime_state, const HdfsScannerParams& scanner_params) {
    if (!scanner_params.deletes.empty()) {
        SCOPED_RAW_TIMER(&_app_stats.iceberg_delete_file_build_ns);
        auto iceberg_delete_builder =
                std::make_unique<IcebergDeleteBuilder>(_skip_rows_ctx, runtime_state, scanner_params);
        for (const auto& delete_file : scanner_params.deletes) {
            if (delete_file->file_content == TIcebergFileContent::POSITION_DELETES) {
                RETURN_IF_ERROR(iceberg_delete_builder->build_parquet(*delete_file));
            } else {
                const auto s = strings::Substitute("Unsupported iceberg file content: $0 in the scanner thread",
                                                   delete_file->file_content);
                LOG(WARNING) << s;
                return Status::InternalError(s);
            }
        }
        _app_stats.iceberg_delete_files_per_scan += scanner_params.deletes.size();
    } else if (scanner_params.paimon_deletion_file != nullptr) {
        std::unique_ptr<PaimonDeleteFileBuilder> paimon_delete_file_builder(
                new PaimonDeleteFileBuilder(scanner_params.fs, _skip_rows_ctx));
        RETURN_IF_ERROR(paimon_delete_file_builder->build(scanner_params.paimon_deletion_file.get()));
    } else if (scanner_params.deletion_vector_descriptor != nullptr) {
        if (scanner_params.split_context != nullptr) {
            auto split_ctx = down_cast<const parquet::SplitContext*>(scanner_params.split_context);
            _skip_rows_ctx = split_ctx->skip_rows_ctx;
            return Status::OK();
        }
        SCOPED_RAW_TIMER(&_app_stats.deletion_vector_build_ns);
        std::unique_ptr<DeletionVector> dv = std::make_unique<DeletionVector>(scanner_params);
        RETURN_IF_ERROR(dv->fill_row_indexes(_skip_rows_ctx));
        _app_stats.deletion_vector_build_count += 1;
    }
    return Status::OK();
}

bool HdfsParquetScanner::_can_use_external_s2_sidecar() const {
    if (_scanner_params.spatial_search_option == nullptr || !_scanner_params.spatial_search_option->enable_use_s2_index) {
        return false;
    }
    auto* slot = find_spatial_slot(_scanner_params);
    return slot != nullptr && slot->type().type == TYPE_VARBINARY;
}

StatusOr<std::shared_ptr<S2PointIndexReader>> HdfsParquetScanner::_build_external_s2_sidecar(RuntimeState* runtime_state) {
    auto* spatial_slot = find_spatial_slot(_scanner_params);
    if (spatial_slot == nullptr) {
        return Status::NotFound("spatial slot not found");
    }

    THdfsScanRange full_scan_range = *_scanner_params.scan_range;
    full_scan_range.offset = 0;
    full_scan_range.length = _file->get_size().value();
    full_scan_range.first_row_id = 0;

    HdfsScannerContext build_ctx;
    build_ctx.slot_descs = _scanner_params.tuple_desc->slots();
    build_ctx.scan_range = &full_scan_range;
    build_ctx.scan_range_id = _scanner_params.scan_range_id;
    build_ctx.case_sensitive = _scanner_params.case_sensitive;
    build_ctx.hive_column_names = _scanner_params.hive_column_names;
    build_ctx.use_file_metacache = _scanner_params.use_file_metacache;
    build_ctx.use_file_pagecache = _scanner_params.use_file_pagecache;
    build_ctx.timezone = runtime_state->timezone();
    build_ctx.lake_schema = _scanner_params.lake_schema;
    build_ctx.stats = &_app_stats;
    build_ctx.lazy_column_coalesce_counter = _scanner_params.lazy_column_coalesce_counter;
    build_ctx.global_dictmaps = _scanner_params.global_dictmaps;
    build_ctx.parquet_bloom_filter_enable = false;
    build_ctx.parquet_page_index_enable = false;

    HdfsScannerContext::ColumnInfo column;
    column.slot_desc = spatial_slot;
    column.idx_in_chunk = 0;
    column.decode_needed = true;
    build_ctx.materialized_columns.emplace_back(std::move(column));
    build_ctx.force_active_slot_ids.insert(spatial_slot->id());

    auto build_reader = std::make_shared<parquet::FileReader>(runtime_state->chunk_size(), _file.get(),
                                                              _file->get_size().value(), _scanner_params.datacache_options,
                                                              _shared_buffered_input_stream.get(), nullptr);
    RETURN_IF_ERROR(build_reader->init(&build_ctx));

    std::vector<SlotDescriptor*> read_slots{spatial_slot};
    ASSIGN_OR_RETURN(ChunkPtr chunk, ChunkHelper::new_chunk_checked(read_slots, runtime_state->chunk_size()));

    S2IndexSoA soa;
    uint32_t row_id = 0;
    double min_lat = 0;
    double max_lat = 0;
    double min_lng = 0;
    double max_lng = 0;
    bool has_valid_point = false;

    while (true) {
        chunk->reset();
        Status status = build_reader->get_next(&chunk);
        if (!status.ok() && !status.is_end_of_file()) {
            return status;
        }

        auto column_ptr = chunk->get_column_by_slot_id(spatial_slot->id());
        if (column_ptr != nullptr) {
            auto* raw_col = column_ptr.get();
            const uint8_t* null_data = nullptr;
            if (raw_col->is_nullable()) {
                auto* nullable = down_cast<const NullableColumn*>(raw_col);
                null_data = nullable->null_column_data().data();
                raw_col = nullable->data_column().get();
            }

            if (raw_col->is_binary()) {
                auto* bin_col = down_cast<const BinaryColumn*>(raw_col);
                for (size_t i = 0; i < chunk->num_rows(); ++i, ++row_id) {
                    if (null_data != nullptr && null_data[i]) {
                        continue;
                    }
                    Slice slice = bin_col->get_slice(i);
                    double lng = 0;
                    double lat = 0;
                    if (!decode_wkb_point(slice.data, slice.size, &lng, &lat)) {
                        continue;
                    }
                    if (!has_valid_point) {
                        min_lat = max_lat = lat;
                        min_lng = max_lng = lng;
                        has_valid_point = true;
                    } else {
                        min_lat = std::min(min_lat, lat);
                        max_lat = std::max(max_lat, lat);
                        min_lng = std::min(min_lng, lng);
                        max_lng = std::max(max_lng, lng);
                    }
                    soa.cell_ids.emplace_back(S2IndexFilter::point_cell_id(lat, lng));
                    soa.row_ids.emplace_back(row_id);
                }
            } else {
                row_id += chunk->num_rows();
            }
        }

        if (status.is_end_of_file()) {
            break;
        }
    }

    if (!has_valid_point) {
        min_lat = max_lat = min_lng = max_lng = 0;
    }

    return S2SidecarIndexManager::instance()->build_and_cache(_scanner_params.path, _file->get_size().value(), row_id,
                                                              soa, min_lat, max_lat, min_lng, max_lng);
}

Status HdfsParquetScanner::_install_external_s2_pruning(const std::shared_ptr<S2PointIndexReader>& sidecar_reader) {
    auto& opt = _scanner_params.spatial_search_option;
    opt->ensure_covering();
    opt->ensure_bbox();
    if (!opt->cached_covering.has_value() || opt->cached_covering->empty()) {
        return Status::OK();
    }

    if (sidecar_reader->num_rows() == 0 || sidecar_reader->num_indexed() != sidecar_reader->num_rows()) {
        _app_stats.external_s2_sidecar_fallback_files += 1;
        return Status::OK();
    }

    if (opt->cached_bbox.has_value()) {
        const auto& bbox = opt->cached_bbox.value();
        if (!sidecar_reader->bbox_overlaps(bbox.min_lat, bbox.max_lat, bbox.min_lng, bbox.max_lng)) {
            _app_stats.external_s2_sidecar_pruned_rows += sidecar_reader->num_rows();
            _no_data_by_external_s2_sidecar = true;
            return Status::OK();
        }
    }

    std::vector<uint64_t> matched_bitset((sidecar_reader->num_rows() + 63) / 64, 0);
    uint32_t matched_count = 0;
    RETURN_IF_ERROR(sidecar_reader->query_bitset(opt->cached_covering.value(), matched_bitset.data(),
                                                 sidecar_reader->num_rows(), &matched_count));

    if (matched_count == 0) {
        _app_stats.external_s2_sidecar_pruned_rows += sidecar_reader->num_rows();
        _no_data_by_external_s2_sidecar = true;
        return Status::OK();
    }

    if (matched_count == sidecar_reader->num_rows()) {
        return Status::OK();
    }

    roaring64_bitmap_t* bitmap = _skip_rows_ctx->deletion_bitmap != nullptr ? nullptr : roaring64_bitmap_create();
    if (_skip_rows_ctx->deletion_bitmap == nullptr) {
        _skip_rows_ctx->deletion_bitmap = std::make_shared<DeletionBitmap>(bitmap);
    }
    for (uint32_t row_id = 0; row_id < sidecar_reader->num_rows(); ++row_id) {
        if (!bitset_contains(matched_bitset, row_id)) {
            _skip_rows_ctx->deletion_bitmap->add_value(row_id);
        }
    }
    _skip_rows_ctx->has_external_spatial_skip_rows = true;
    _app_stats.external_s2_sidecar_pruned_rows += (sidecar_reader->num_rows() - matched_count);
    return Status::OK();
}

Status HdfsParquetScanner::_prepare_external_s2_sidecar(RuntimeState* runtime_state) {
    if (!_can_use_external_s2_sidecar()) {
        return Status::OK();
    }

    std::shared_ptr<S2PointIndexReader> sidecar_reader;
    {
        SCOPED_RAW_TIMER(&_app_stats.external_s2_sidecar_query_ns);
        sidecar_reader = S2SidecarIndexManager::instance()->get_cached(_scanner_params.path, _file->get_size().value());
    }
    if (sidecar_reader != nullptr) {
        _app_stats.external_s2_sidecar_hit_files += 1;
        return _install_external_s2_pruning(sidecar_reader);
    }

    _app_stats.external_s2_sidecar_miss_files += 1;
    if (!config::enable_iceberg_parquet_external_s2_sidecar_build) {
        _app_stats.external_s2_sidecar_fallback_files += 1;
        return Status::OK();
    }

    {
        SCOPED_RAW_TIMER(&_app_stats.external_s2_sidecar_build_ns);
        ASSIGN_OR_RETURN(sidecar_reader, _build_external_s2_sidecar(runtime_state));
    }
    return _install_external_s2_pruning(sidecar_reader);
}

void HdfsParquetScanner::do_update_counter(HdfsScanProfile* profile) {
    RuntimeProfile* root = profile->runtime_profile;
    // deletion vector build only in the first task which used for split sub-tasks,
    // and do not need to re-build in sub io tasks.
    do_update_deletion_vector_build_counter(root);
    // if we have split tasks, we don't need to update counter
    // and we will update those counters in sub io tasks.
    if (has_split_tasks()) {
        return;
    }

    RuntimeProfile::Counter* request_bytes_read = nullptr;
    RuntimeProfile::Counter* request_bytes_read_uncompressed = nullptr;
    RuntimeProfile::Counter* level_decode_timer = nullptr;
    RuntimeProfile::Counter* value_decode_timer = nullptr;
    RuntimeProfile::Counter* page_read_timer = nullptr;
    RuntimeProfile::Counter* page_read_counter = nullptr;
    RuntimeProfile::Counter* page_cache_read_counter = nullptr;
    RuntimeProfile::Counter* page_cache_write_counter = nullptr;
    RuntimeProfile::Counter* page_cache_read_decompressed_counter = nullptr;
    RuntimeProfile::Counter* page_cache_read_compressed_counter = nullptr;

    // reader init
    RuntimeProfile::Counter* footer_read_timer = nullptr;
    RuntimeProfile::Counter* footer_cache_write_counter = nullptr;
    RuntimeProfile::Counter* footer_cache_write_bytes = nullptr;
    RuntimeProfile::Counter* footer_cache_write_fail_counter = nullptr;
    RuntimeProfile::Counter* footer_cache_read_counter = nullptr;
    RuntimeProfile::Counter* footer_cache_read_timer = nullptr;
    RuntimeProfile::Counter* column_reader_init_timer = nullptr;

    // dict filter
    RuntimeProfile::Counter* group_chunk_read_timer = nullptr;
    RuntimeProfile::Counter* group_dict_filter_timer = nullptr;
    RuntimeProfile::Counter* group_dict_decode_timer = nullptr;

    // io coalesce
    RuntimeProfile::Counter* group_active_lazy_coalesce_together = nullptr;
    RuntimeProfile::Counter* group_active_lazy_coalesce_seperately = nullptr;

    // page statistics
    RuntimeProfile::Counter* has_page_statistics = nullptr;
    // page skip
    RuntimeProfile::Counter* page_skip = nullptr;
    // round-by-round
    RuntimeProfile::Counter* group_min_round_cost = nullptr;
    // page index
    RuntimeProfile::Counter* rows_before_page_index = nullptr;
    RuntimeProfile::Counter* page_index_timer = nullptr;
    // filter stats
    RuntimeProfile::Counter* total_row_groups = nullptr;
    RuntimeProfile::Counter* filtered_row_groups = nullptr;

    RuntimeProfile::Counter* statistics_tried_counter = nullptr;
    RuntimeProfile::Counter* statistics_success_counter = nullptr;
    RuntimeProfile::Counter* page_index_tried_counter = nullptr;
    RuntimeProfile::Counter* page_index_success_counter = nullptr;
    RuntimeProfile::Counter* page_index_filter_group_counter = nullptr;
    RuntimeProfile::Counter* bloom_filter_tried_counter = nullptr;
    RuntimeProfile::Counter* bloom_filter_success_counter = nullptr;
    RuntimeProfile::Counter* external_s2_sidecar_hit_files = nullptr;
    RuntimeProfile::Counter* external_s2_sidecar_miss_files = nullptr;
    RuntimeProfile::Counter* external_s2_sidecar_build_time = nullptr;
    RuntimeProfile::Counter* external_s2_sidecar_query_time = nullptr;
    RuntimeProfile::Counter* external_s2_sidecar_pruned_row_groups = nullptr;
    RuntimeProfile::Counter* external_s2_sidecar_pruned_rows = nullptr;
    RuntimeProfile::Counter* external_s2_sidecar_fallback_files = nullptr;

    ADD_COUNTER(root, kParquetProfileSectionPrefix, TUnit::NONE);
    request_bytes_read = ADD_CHILD_COUNTER(root, "RequestBytesRead", TUnit::BYTES, kParquetProfileSectionPrefix);
    request_bytes_read_uncompressed =
            ADD_CHILD_COUNTER(root, "RequestBytesReadUncompressed", TUnit::BYTES, kParquetProfileSectionPrefix);

    footer_cache_write_counter =
            ADD_CHILD_COUNTER(root, "FooterCacheWriteCount", TUnit::UNIT, kParquetProfileSectionPrefix);
    footer_cache_write_bytes =
            ADD_CHILD_COUNTER(root, "FooterCacheWriteBytes", TUnit::BYTES, kParquetProfileSectionPrefix);
    footer_cache_write_fail_counter =
            ADD_CHILD_COUNTER(root, "FooterCacheWriteFailCount", TUnit::UNIT, kParquetProfileSectionPrefix);
    footer_cache_read_counter =
            ADD_CHILD_COUNTER(root, "FooterCacheReadCount", TUnit::UNIT, kParquetProfileSectionPrefix);
    footer_cache_read_timer = ADD_CHILD_TIMER(root, "FooterCacheReadTimer", kParquetProfileSectionPrefix);

    level_decode_timer = ADD_CHILD_TIMER(root, "LevelDecodeTime", kParquetProfileSectionPrefix);
    value_decode_timer = ADD_CHILD_TIMER(root, "ValueDecodeTime", kParquetProfileSectionPrefix);

    page_read_timer = ADD_CHILD_TIMER(root, "PageReadTime", kParquetProfileSectionPrefix);
    page_read_counter = ADD_CHILD_COUNTER(root, "PageReaderCounter", TUnit::UNIT, kParquetProfileSectionPrefix);
    page_cache_read_counter =
            ADD_CHILD_COUNTER(root, "PageCacheReadCounter", TUnit::UNIT, kParquetProfileSectionPrefix);
    page_cache_write_counter =
            ADD_CHILD_COUNTER(root, "PageCacheWriteCounter", TUnit::UNIT, kParquetProfileSectionPrefix);
    page_cache_read_decompressed_counter =
            ADD_CHILD_COUNTER(root, "PageCacheReadDecompressedCounter", TUnit::UNIT, kParquetProfileSectionPrefix);
    page_cache_read_compressed_counter =
            ADD_CHILD_COUNTER(root, "PageCacheReadCompressedCounter", TUnit::UNIT, kParquetProfileSectionPrefix);
    footer_read_timer = ADD_CHILD_TIMER(root, "ReaderInitFooterRead", kParquetProfileSectionPrefix);
    column_reader_init_timer = ADD_CHILD_TIMER(root, "ReaderInitColumnReaderInit", kParquetProfileSectionPrefix);

    group_chunk_read_timer = ADD_CHILD_TIMER(root, "GroupChunkRead", kParquetProfileSectionPrefix);
    group_dict_filter_timer = ADD_CHILD_TIMER(root, "GroupDictFilter", kParquetProfileSectionPrefix);
    group_dict_decode_timer = ADD_CHILD_TIMER(root, "GroupDictDecode", kParquetProfileSectionPrefix);

    group_active_lazy_coalesce_together = ADD_CHILD_COUNTER(root, "GroupActiveLazyColumnIOCoalesceTogether",
                                                            TUnit::UNIT, kParquetProfileSectionPrefix);
    group_active_lazy_coalesce_seperately = ADD_CHILD_COUNTER(root, "GroupActiveLazyColumnIOCoalesceSeperately",
                                                              TUnit::UNIT, kParquetProfileSectionPrefix);

    has_page_statistics = ADD_CHILD_COUNTER(root, "HasPageStatistics", TUnit::UNIT, kParquetProfileSectionPrefix);
    page_skip = ADD_CHILD_COUNTER(root, "PageSkipCounter", TUnit::UNIT, kParquetProfileSectionPrefix);
    group_min_round_cost = root->AddLowWaterMarkCounter(
            "GroupMinRound", TUnit::UNIT, RuntimeProfile::Counter::create_strategy(TCounterAggregateType::AVG),
            kParquetProfileSectionPrefix);
    rows_before_page_index = ADD_CHILD_COUNTER(root, "RowsBeforePageIndex", TUnit::UNIT, kParquetProfileSectionPrefix);
    page_index_timer = ADD_CHILD_TIMER(root, "PageIndexTime", kParquetProfileSectionPrefix);
    total_row_groups = ADD_CHILD_COUNTER(root, "TotalRowGroups", TUnit::UNIT, kParquetProfileSectionPrefix);
    filtered_row_groups = ADD_CHILD_COUNTER(root, "FilteredRowGroups", TUnit::UNIT, kParquetProfileSectionPrefix);
    ADD_CHILD_COUNTER(root, "ReaderFilterCounter", TUnit::NONE, kParquetProfileSectionPrefix);
    statistics_tried_counter = ADD_CHILD_COUNTER(root, "StatisticsTriedCounter", TUnit::UNIT, "ReaderFilterCounter");
    statistics_success_counter =
            ADD_CHILD_COUNTER(root, "StatisticsSuccessCounter", TUnit::UNIT, "ReaderFilterCounter");
    page_index_tried_counter = ADD_CHILD_COUNTER(root, "PageIndexTriedCounter", TUnit::UNIT, "ReaderFilterCounter");
    page_index_success_counter = ADD_CHILD_COUNTER(root, "PageIndexSuccessCounter", TUnit::UNIT, "ReaderFilterCounter");
    page_index_filter_group_counter =
            ADD_CHILD_COUNTER(root, "PageIndexFilterGroupCounter", TUnit::UNIT, "ReaderFilterCounter");
    bloom_filter_tried_counter = ADD_CHILD_COUNTER(root, "BloomFilterTriedCounter", TUnit::UNIT, "ReaderFilterCounter");
    bloom_filter_success_counter =
            ADD_CHILD_COUNTER(root, "BloomFilterSuccessCounter", TUnit::UNIT, "ReaderFilterCounter");
    external_s2_sidecar_hit_files =
            ADD_CHILD_COUNTER(root, "ExternalS2SidecarHitFiles", TUnit::UNIT, kParquetProfileSectionPrefix);
    external_s2_sidecar_miss_files =
            ADD_CHILD_COUNTER(root, "ExternalS2SidecarMissFiles", TUnit::UNIT, kParquetProfileSectionPrefix);
    external_s2_sidecar_build_time =
            ADD_CHILD_TIMER(root, "ExternalS2SidecarBuildTime", kParquetProfileSectionPrefix);
    external_s2_sidecar_query_time =
            ADD_CHILD_TIMER(root, "ExternalS2SidecarQueryTime", kParquetProfileSectionPrefix);
    external_s2_sidecar_pruned_row_groups =
            ADD_CHILD_COUNTER(root, "ExternalS2SidecarPrunedRowGroups", TUnit::UNIT, kParquetProfileSectionPrefix);
    external_s2_sidecar_pruned_rows =
            ADD_CHILD_COUNTER(root, "ExternalS2SidecarPrunedRows", TUnit::UNIT, kParquetProfileSectionPrefix);
    external_s2_sidecar_fallback_files =
            ADD_CHILD_COUNTER(root, "ExternalS2SidecarFallbackFiles", TUnit::UNIT, kParquetProfileSectionPrefix);

    COUNTER_UPDATE(request_bytes_read, _app_stats.request_bytes_read);
    COUNTER_UPDATE(request_bytes_read_uncompressed, _app_stats.request_bytes_read_uncompressed);
    COUNTER_UPDATE(value_decode_timer, _app_stats.value_decode_ns);
    COUNTER_UPDATE(level_decode_timer, _app_stats.level_decode_ns);
    COUNTER_UPDATE(page_read_timer, _app_stats.page_read_ns);
    COUNTER_UPDATE(page_read_counter, _app_stats.page_read_counter);
    COUNTER_UPDATE(page_cache_read_counter, _app_stats.page_cache_read_counter);
    COUNTER_UPDATE(page_cache_write_counter, _app_stats.page_cache_write_counter);
    COUNTER_UPDATE(page_cache_read_decompressed_counter, _app_stats.page_cache_read_decompressed_counter);
    COUNTER_UPDATE(page_cache_read_compressed_counter, _app_stats.page_cache_read_compressed_counter);
    COUNTER_UPDATE(footer_read_timer, _app_stats.footer_read_ns);
    COUNTER_UPDATE(footer_cache_write_counter, _app_stats.footer_cache_write_count);
    COUNTER_UPDATE(footer_cache_write_bytes, _app_stats.footer_cache_write_bytes);
    COUNTER_UPDATE(footer_cache_write_fail_counter, _app_stats.footer_cache_write_fail_count);
    COUNTER_UPDATE(footer_cache_read_counter, _app_stats.footer_cache_read_count);
    COUNTER_UPDATE(footer_cache_read_timer, _app_stats.footer_cache_read_ns);
    COUNTER_UPDATE(column_reader_init_timer, _app_stats.column_reader_init_ns);
    COUNTER_UPDATE(group_chunk_read_timer, _app_stats.group_chunk_read_ns);
    COUNTER_UPDATE(group_dict_filter_timer, _app_stats.group_dict_filter_ns);
    COUNTER_UPDATE(group_dict_decode_timer, _app_stats.group_dict_decode_ns);
    COUNTER_UPDATE(group_active_lazy_coalesce_together, _app_stats.group_active_lazy_coalesce_together);
    COUNTER_UPDATE(group_active_lazy_coalesce_seperately, _app_stats.group_active_lazy_coalesce_seperately);
    int64_t page_stats = _app_stats.has_page_statistics ? 1 : 0;
    COUNTER_UPDATE(has_page_statistics, page_stats);
    COUNTER_UPDATE(page_skip, _app_stats.page_skip);
    COUNTER_SET(group_min_round_cost, _app_stats.group_min_round_cost);
    do_update_iceberg_v2_counter(root, kParquetProfileSectionPrefix);
    do_update_deletion_vector_filter_counter(root);
    COUNTER_UPDATE(rows_before_page_index, _app_stats.rows_before_page_index);
    COUNTER_UPDATE(page_index_timer, _app_stats.page_index_ns);
    COUNTER_UPDATE(total_row_groups, _app_stats.parquet_total_row_groups);
    COUNTER_UPDATE(filtered_row_groups, _app_stats.parquet_filtered_row_groups);

    COUNTER_UPDATE(statistics_tried_counter, _app_stats._optimzation_counter.statistics_tried_counter);
    COUNTER_UPDATE(statistics_success_counter, _app_stats._optimzation_counter.statistics_success_counter);
    COUNTER_UPDATE(page_index_tried_counter, _app_stats._optimzation_counter.page_index_tried_counter);
    COUNTER_UPDATE(page_index_success_counter, _app_stats._optimzation_counter.page_index_success_counter);
    COUNTER_UPDATE(page_index_filter_group_counter, _app_stats._optimzation_counter.page_index_filter_group_counter);
    COUNTER_UPDATE(bloom_filter_tried_counter, _app_stats._optimzation_counter.bloom_filter_tried_counter);
    COUNTER_UPDATE(bloom_filter_success_counter, _app_stats._optimzation_counter.bloom_filter_success_counter);
    COUNTER_UPDATE(external_s2_sidecar_hit_files, _app_stats.external_s2_sidecar_hit_files);
    COUNTER_UPDATE(external_s2_sidecar_miss_files, _app_stats.external_s2_sidecar_miss_files);
    COUNTER_UPDATE(external_s2_sidecar_build_time, _app_stats.external_s2_sidecar_build_ns);
    COUNTER_UPDATE(external_s2_sidecar_query_time, _app_stats.external_s2_sidecar_query_ns);
    COUNTER_UPDATE(external_s2_sidecar_pruned_row_groups, _app_stats.external_s2_sidecar_pruned_row_groups);
    COUNTER_UPDATE(external_s2_sidecar_pruned_rows, _app_stats.external_s2_sidecar_pruned_rows);
    COUNTER_UPDATE(external_s2_sidecar_fallback_files, _app_stats.external_s2_sidecar_fallback_files);

    if (_scanner_ctx.conjuncts_manager != nullptr &&
        _runtime_state->fragment_ctx()->pred_tree_params().enable_show_in_profile) {
        root->add_info_string("ParquetPredicateTreeFilter", _scanner_ctx.predicate_tree.root().debug_string());
    }
}

Status HdfsParquetScanner::do_open(RuntimeState* runtime_state) {
    RETURN_IF_ERROR(open_random_access_file());
    RETURN_IF_ERROR(_prepare_external_s2_sidecar(runtime_state));
    if (_no_data_by_external_s2_sidecar) {
        return Status::OK();
    }
    // create file reader
    _reader = std::make_shared<parquet::FileReader>(runtime_state->chunk_size(), _file.get(), _file->get_size().value(),
                                                    _scanner_params.datacache_options,
                                                    _shared_buffered_input_stream.get(), _skip_rows_ctx);
    SCOPED_RAW_TIMER(&_app_stats.reader_init_ns);
    RETURN_IF_ERROR(_reader->init(&_scanner_ctx));
    return Status::OK();
}

Status HdfsParquetScanner::do_get_next(RuntimeState* runtime_state, ChunkPtr* chunk) {
    if (_no_data_by_external_s2_sidecar) {
        return Status::EndOfFile("");
    }
    Status status = _reader->get_next(chunk);
    return status;
}

void HdfsParquetScanner::do_close(RuntimeState* runtime_state) noexcept {
    _reader.reset();
}

} // namespace starrocks
