#!/usr/bin/env python3
# Copyright 2021-present StarRocks, Inc. All rights reserved.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     https://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import argparse
import re
import sys
from pathlib import Path


DEFAULT_METRICS = [
    "QueryExecutionWallTime",
    "QueryCumulativeScanTime",
    "resultDataFiles",
    "skippedDataFiles",
    "ScanRanges",
    "TotalRowGroups",
    "FilteredRowGroups",
    "RawRowsRead",
    "BytesRead",
    "IOTaskExecTime",
    "ExprFilterTime",
    "GroupChunkRead",
    "OpenFile",
    "ReaderInit",
    "GetS2RowRangesTime",
    "S2IndexFilterRows",
]


def read_profile_text(path: str | None) -> str:
    if path:
        return Path(path).read_text(encoding="utf-8")
    return sys.stdin.read()


def extract_total_profile_time(profile_text: str) -> str | None:
    match = re.search(r"Total\s+time[:=]\s*([^\n|]+)", profile_text, re.IGNORECASE)
    if match:
        return match.group(1).strip()
    return None


def extract_metric_values(profile_text: str, metric_name: str) -> list[str]:
    patterns = [
        re.compile(rf"(?:^|\n)[^\n]*\b{re.escape(metric_name)}\b\s*[:=]\s*([^\n|]+)", re.IGNORECASE),
        re.compile(rf"(?:^|\n)[^\n]*-\s*{re.escape(metric_name)}\s*[:=]\s*([^\n|]+)", re.IGNORECASE),
    ]
    values = []
    for pattern in patterns:
        for match in pattern.finditer(profile_text):
            value = clean_value(match.group(1))
            if value and value not in values:
                values.append(value)
    return values


def clean_value(raw_value: str) -> str:
    value = raw_value.strip()
    value = value.strip("`")
    value = re.sub(r"\s+\[[^\]]*\]\s*$", "", value)
    value = value.rstrip("|").strip()
    return value


def format_metric(metric_name: str, values: list[str]) -> str | None:
    if not values:
        return None
    if len(values) == 1:
        return values[0]
    return f"{values[0]} (matches: {', '.join(values)})"


def build_summary(query_id: str | None, profile_text: str, metrics: list[str]) -> str:
    lines = []
    lines.append("## Profile Summary")
    lines.append("")
    if query_id:
        lines.append(f"- Query ID: `{query_id}`")

    total_time = extract_total_profile_time(profile_text)
    if total_time:
        lines.append(f"- Total profile time: `{total_time}`")

    for metric_name in metrics:
        values = extract_metric_values(profile_text, metric_name)
        formatted = format_metric(metric_name, values)
        if formatted is not None:
            lines.append(f"- `{metric_name}`: `{formatted}`")

    if len(lines) <= 2:
        lines.append("- No known timing metrics were found in the supplied profile text.")

    return "\n".join(lines)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Extract time-consumed metrics from StarRocks get_query_profile output."
    )
    parser.add_argument(
        "--profile-file",
        help="Path to a file containing the output of get_query_profile(...). Reads stdin if omitted.",
    )
    parser.add_argument(
        "--query-id",
        help="Optional query ID to include in the generated markdown summary.",
    )
    parser.add_argument(
        "--metric",
        action="append",
        default=[],
        help="Additional metric name to extract. Can be specified multiple times.",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    profile_text = read_profile_text(args.profile_file)
    metrics = DEFAULT_METRICS.copy()
    for metric in args.metric:
        if metric not in metrics:
            metrics.append(metric)
    print(build_summary(args.query_id, profile_text, metrics))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
