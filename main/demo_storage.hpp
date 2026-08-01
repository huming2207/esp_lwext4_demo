/*
 * SPDX-License-Identifier: CC0-1.0
 */

#pragma once

#include <stdbool.h>

#include "esp_blockdev.h"
#include "esp_err.h"
#include "lwext4_port_bdl.h"
#include "sdmmc_cmd.h"

struct demo_storage {
    sdmmc_host_t host;
    sdmmc_card_t card;
    esp_blockdev_handle_t lower;
    lwext4_port_bdl_t *adapter;
    bool host_initialized;
    bool slot_initialized;
    bool device_registered;
    bool mounted;
    bool journal_started;
    bool vfs_registered;
};

esp_err_t demo_storage_init(demo_storage *storage);
esp_err_t demo_storage_checkpoint(demo_storage *storage);
esp_err_t demo_storage_remount(demo_storage *storage);
esp_err_t demo_storage_deinit(demo_storage *storage);

const char *demo_storage_base_path(void);
