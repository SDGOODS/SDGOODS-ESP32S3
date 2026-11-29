/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 完整控制中心 profile（从谷仓牧场移植，Apache-2.0）
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * ccport 移植适配：为控制中心（sdgoods_cc.c）提供 sdgoods_launcher_space()。
 *
 * 牧场 2.0 在 slot_manifest.c 里实现它，依赖 2.0 槽表 API（sdgoods_slot_table.h /
 * sdgoods_slot_free_ranges 等），这些在本种子 1.0 工程里不存在。这里按种子工程现有的
 * 「ota 分区 + NVS manifest」口径给出一个等价只读查询，字段名与牧场完全一致：
 *   total_bytes = 各 ota 分区大小之和
 *   free_total  = 空槽容量之和（分区大小 − 槽尾封面保留）
 *   free_single = 单个空槽的最大可用容量
 *   free_slots  = 空槽个数
 */
#include "sdgoods_launcher.h"
#include "sdgoods_launcher_int.h"
#include "sdgoods_slot_cover.h"

#include "esp_partition.h"
#include "esp_err.h"
#include <stdbool.h>
#include <string.h>

esp_err_t sdgoods_launcher_space(sdgoods_slot_space_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    sdgoods_slot_entry_t entries[SDGOODS_SLOT_COUNT_MAX];
    size_t cnt = 0;
    sdgoods_launcher_list_installed(entries, SDGOODS_SLOT_COUNT_MAX, &cnt);

    const int n = sdgoods_launcher_slot_count();
    for (int i = 0; i < n; i++) {
        const esp_partition_t *p = sdgoods_slot_partition(i);
        if (!p) {
            continue;
        }
        out->total_bytes += (uint32_t)p->size;

        bool installed = false;
        for (size_t j = 0; j < cnt; j++) {
            if (entries[j].slot_idx == (uint8_t)i
                && entries[j].state == SDG_SLOT_INSTALLED) {
                installed = true;
                break;
            }
        }
        if (installed) {
            continue;
        }

        uint32_t cap = (p->size > SDGOODS_SLOT_COVER_RESERVE_BYTES)
                     ? (uint32_t)p->size - (uint32_t)SDGOODS_SLOT_COVER_RESERVE_BYTES
                     : 0;
        out->free_total += cap;
        if (cap > out->free_single) {
            out->free_single = cap;
        }
        out->free_slots++;
    }
    return ESP_OK;
}
