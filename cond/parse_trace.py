#!/usr/bin/env python3
# -*- coding: utf-8 -*-
#******************************************************************************
# Copyright (c) 2026 Huawei Technologies Co., Ltd.
# LowLatencyLib is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
# http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.
#******************************************************************************

import csv
from collections import defaultdict
import time

def parse_log_to_compact_csv(log_path, csv_path):
    """
    生成紧凑 CSV：每列是一个事件（组合键），列中按时间升序排列该事件的所有时间戳。
    不同列的行数可能不同，短列底部填充空字符串。
    """
    start_total = time.time()

    print("正在解析日志...")
    start_parse = time.time()
    key_to_timestamps = defaultdict(list)   # 组合键 -> 时间戳列表（保持原始顺序，后续排序）

    with open(log_path, 'r', encoding='utf-8') as f:
        for line in f:
            line = line.strip()
            if not line or line[0] != '[':
                continue
            end_bracket = line.find(']')
            if end_bracket == -1:
                continue
            ts = line[1:end_bracket]
            rest = line[end_bracket+1:].strip()
            parts = rest.split()
            if len(parts) < 3:
                continue
            tid = parts[0].split('=')[1]
            func = parts[1]
            event = parts[2]
            key = f"{tid}-{func}-{event}"
            key_to_timestamps[key].append(ts)

    if not key_to_timestamps:
        print("未找到有效记录")
        return

    # 对每个事件的时间戳列表排序（字符串排序，格式统一）
    print("排序各事件时间戳...")
    for key in key_to_timestamps:
        key_to_timestamps[key].sort()

    # 确定最大行数（最长的列）
    max_len = max(len(lst) for lst in key_to_timestamps.values())
    print(f"事件种类数: {len(key_to_timestamps):,}，最大行数: {max_len:,}")

    # 写入 CSV
    print("开始写入 CSV...")
    start_write = time.time()
    # 获取排序后的事件名（列名），保证输出顺序稳定
    sorted_keys = sorted(key_to_timestamps.keys())

    with open(csv_path, 'w', newline='', encoding='utf-8') as csvfile:
        writer = csv.writer(csvfile)
        writer.writerow(sorted_keys)   # 表头

        # 逐行写入：第 i 行，每列取该列的第 i 个元素（若存在），否则空字符串
        for i in range(max_len):
            row = []
            for key in sorted_keys:
                ts_list = key_to_timestamps[key]
                if i < len(ts_list):
                    row.append(ts_list[i])
                else:
                    row.append('')
            writer.writerow(row)
            if (i + 1) % 50000 == 0:
                print(f"已写入 {i+1:,} / {max_len:,} 行")

    print(f"CSV 写入完成，耗时 {time.time()-start_write:.2f} 秒")
    print(f"总耗时 {time.time()-start_total:.2f} 秒，文件保存至: {csv_path}")

if __name__ == "__main__":
    parse_log_to_compact_csv("/tmp/cond_trace.log", "output_compact.csv")