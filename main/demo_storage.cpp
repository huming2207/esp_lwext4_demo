/*
 * SPDX-License-Identifier: CC0-1.0
 */

#include "demo_storage.hpp"

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <new>

#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_lwext4.h"
#include "esp_log.h"
#include "esp_private/esp_cache_private.h"
#include "esp_timer.h"
#include "ext4.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

namespace
{

    constexpr char TAG[] = "demo_storage";
    constexpr char DEVICE_NAME[] = "sdcard";
    constexpr char LWEXT4_MOUNT_POINT[] = "/ext/";
    constexpr char VFS_BASE_PATH[] = "/sd";
    constexpr uint32_t FILESYSTEM_BLOCK_SIZE = 4096;

#if CONFIG_LWEXT4_DEMO_FORMAT_IF_MOUNT_FAILED || CONFIG_LWEXT4_DEMO_ALWAYS_FORMAT
    constexpr int64_t FORMAT_PROGRESS_INTERVAL_US = 10 * 1000 * 1000;

    // lwext4_port_bdl_format() calls this periodically so the formatter can
    // yield to the scheduler and report progress on large cards.
    struct format_progress {
        int64_t start_time_us;
        int64_t last_progress_time_us;
        uint64_t last_bytes_read;
        uint64_t last_bytes_written;
    };

    void format_progress_callback(void *arg, uint64_t bytes_read, uint64_t bytes_written)
    {
        auto *progress = static_cast<format_progress *>(arg);
        progress->last_bytes_read = bytes_read;
        progress->last_bytes_written = bytes_written;

        vTaskDelay(1);

        const int64_t now_us = esp_timer_get_time();
        if (now_us - progress->last_progress_time_us < FORMAT_PROGRESS_INTERVAL_US) {
            return;
        }
        progress->last_progress_time_us = now_us;
        const uint64_t elapsed_seconds = static_cast<uint64_t>(now_us - progress->start_time_us) / 1000000U;
        ESP_LOGI(TAG, "Formatting in progress: %" PRIu64 " s elapsed, SD I/O read=%" PRIu64 " KiB, written=%" PRIu64 " KiB",
                 elapsed_seconds, bytes_read / 1024U, bytes_written / 1024U);
    }
#endif

    esp_err_t lwext4_result(const char *operation, int result)
    {
        if (result == EOK) {
            return ESP_OK;
        }
        ESP_LOGE(TAG, "%s failed: lwext4 rc=%d", operation, result);
        return ESP_FAIL;
    }

    esp_err_t register_vfs(demo_storage *storage)
    {
        esp_vfs_lwext4_conf_t config = {};
        config.base_path = VFS_BASE_PATH;
        config.mount_point = LWEXT4_MOUNT_POINT;
        config.max_files = CONFIG_LWEXT4_DEMO_MAX_OPEN_FILES;
        config.read_only = false;

        esp_err_t err = esp_vfs_lwext4_register(&config);
        if (err == ESP_OK) {
            storage->vfs_registered = true;
        }
        return err;
    }

    esp_err_t mount_filesystem(demo_storage *storage)
    {
        int rc = ext4_mount(DEVICE_NAME, LWEXT4_MOUNT_POINT, false);
        if (rc != EOK) {
            ESP_LOGE(TAG, "ext4_mount failed: lwext4 rc=%d", rc);
            return ESP_FAIL;
        }
        storage->mounted = true;

        rc = ext4_recover(LWEXT4_MOUNT_POINT);
        if (rc != EOK) {
            ESP_LOGE(TAG, "ext4_recover failed: lwext4 rc=%d", rc);
            return ESP_FAIL;
        }

        rc = ext4_journal_start(LWEXT4_MOUNT_POINT);
        if (rc != EOK) {
            ESP_LOGE(TAG, "ext4_journal_start failed: lwext4 rc=%d", rc);
            return ESP_FAIL;
        }
        storage->journal_started = true;

        return register_vfs(storage);
    }

    esp_err_t unmount_filesystem(demo_storage *storage)
    {
        esp_err_t first_error = ESP_OK;

        if (storage->vfs_registered) {
            esp_err_t err = esp_vfs_lwext4_unregister(VFS_BASE_PATH);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "VFS unregister failed: %s", esp_err_to_name(err));
                return err;
            }
            storage->vfs_registered = false;
        }

        if (storage->mounted) {
            esp_err_t err = lwext4_result("ext4_cache_flush", ext4_cache_flush(LWEXT4_MOUNT_POINT));
            if (first_error == ESP_OK && err != ESP_OK) {
                first_error = err;
            }

            err = lwext4_port_bdl_sync(storage->adapter);
            if (first_error == ESP_OK && err != ESP_OK) {
                ESP_LOGE(TAG, "BDL sync failed: %s", esp_err_to_name(err));
                first_error = err;
            }
        }

        if (storage->journal_started) {
            esp_err_t err = lwext4_result("ext4_journal_stop", ext4_journal_stop(LWEXT4_MOUNT_POINT));
            if (err != ESP_OK) {
                return err;
            }
            storage->journal_started = false;
        }

        if (storage->mounted) {
            esp_err_t err = lwext4_result("ext4_umount", ext4_umount(LWEXT4_MOUNT_POINT));
            if (err != ESP_OK) {
                return err;
            }
            storage->mounted = false;

            // Journal stop and unmount may issue writes after the earlier flush.
            err = lwext4_port_bdl_sync(storage->adapter);
            if (first_error == ESP_OK && err != ESP_OK) {
                first_error = err;
            }
        }
        return first_error;
    }

#if CONFIG_LWEXT4_DEMO_FORMAT_IF_MOUNT_FAILED || CONFIG_LWEXT4_DEMO_ALWAYS_FORMAT
    esp_err_t format_filesystem(demo_storage *storage)
    {
        const esp_blockdev_geometry_t &geometry = storage->lower->geometry;

        ESP_LOGW(TAG,
                 "Formatting the entire SD card as ext3; all existing data will be lost "
                 "(card=%" PRIu64 " MiB, inodes=%" PRIu32 ", journal=%d MiB)",
                 geometry.disk_size / (1024U * 1024U), CONFIG_LWEXT4_DEMO_FORMAT_INODES, CONFIG_LWEXT4_DEMO_FORMAT_JOURNAL_MIB);

        format_progress progress = {};
        progress.start_time_us = esp_timer_get_time();
        progress.last_progress_time_us = progress.start_time_us;

        lwext4_port_bdl_format_config_t config = {};
        config.block_size = FILESYSTEM_BLOCK_SIZE;
        config.inode_size = 256;
        config.inodes = CONFIG_LWEXT4_DEMO_FORMAT_INODES;
        config.journal_blocks = CONFIG_LWEXT4_DEMO_FORMAT_JOURNAL_MIB * 1024U * 1024U / FILESYSTEM_BLOCK_SIZE;
        config.journal = true;
        config.label = "esp_lwext4";
        config.progress = format_progress_callback;
        config.progress_arg = &progress;

        esp_err_t err = lwext4_port_bdl_format(storage->adapter, &config);
        const int64_t now_us = esp_timer_get_time();
        const uint64_t elapsed_seconds = static_cast<uint64_t>(now_us - progress.start_time_us) / 1000000U;
        const uint64_t written_kib = progress.last_bytes_written / 1024U;
        const double write_speed =
            elapsed_seconds != 0 ? static_cast<double>(written_kib) / 1024.0 / static_cast<double>(elapsed_seconds) : 0.0;
        ESP_LOGI(TAG, "Formatting %s after %" PRIu64 " s: SD I/O read=%" PRIu64 " KiB, written=%" PRIu64 " KiB, write %.2f MiB/s",
                 err == ESP_OK ? "finished" : "stopped", elapsed_seconds, progress.last_bytes_read / 1024U, written_kib,
                 write_speed);
        return err;
    }
#endif

    void configure_slot(sdmmc_slot_config_t *slot)
    {
        *slot = SDMMC_SLOT_CONFIG_DEFAULT();
        slot->width = CONFIG_LWEXT4_DEMO_SD_BUS_WIDTH;
        slot->clk = static_cast<gpio_num_t>(CONFIG_LWEXT4_DEMO_SD_CLK);
        slot->cmd = static_cast<gpio_num_t>(CONFIG_LWEXT4_DEMO_SD_CMD);
        slot->d0 = static_cast<gpio_num_t>(CONFIG_LWEXT4_DEMO_SD_D0);
        slot->d1 = static_cast<gpio_num_t>(CONFIG_LWEXT4_DEMO_SD_D1);
        slot->d2 = static_cast<gpio_num_t>(CONFIG_LWEXT4_DEMO_SD_D2);
        slot->d3 = static_cast<gpio_num_t>(CONFIG_LWEXT4_DEMO_SD_D3);
        slot->cd = static_cast<gpio_num_t>(CONFIG_LWEXT4_DEMO_SD_CD);
        slot->wp = static_cast<gpio_num_t>(CONFIG_LWEXT4_DEMO_SD_WP);
#if CONFIG_LWEXT4_DEMO_SD_INTERNAL_PULLUPS
        slot->flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
#else
        slot->flags &= ~SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
#endif
    }

} // namespace

const char *demo_storage_base_path(void)
{
    return VFS_BASE_PATH;
}

esp_err_t demo_storage_init(demo_storage *storage)
{
    if (storage == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *storage = {};

    storage->host = SDMMC_HOST_DEFAULT();
    storage->host.max_freq_khz = CONFIG_LWEXT4_DEMO_SD_FREQ_KHZ;

    sdmmc_slot_config_t slot = {};
    configure_slot(&slot);

    esp_err_t err = storage->host.init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SDMMC host initialization failed: %s", esp_err_to_name(err));
        return err;
    }
    storage->host_initialized = true;

    err = sdmmc_host_init_slot(storage->host.slot, &slot);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SDMMC slot initialization failed: %s", esp_err_to_name(err));
        demo_storage_deinit(storage);
        return err;
    }
    storage->slot_initialized = true;

    err = sdmmc_card_init(&storage->host, &storage->card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No usable SD card: %s", esp_err_to_name(err));
        demo_storage_deinit(storage);
        return err;
    }
    sdmmc_card_print_info(stdout, &storage->card);

    err = sdmmc_get_blockdev(&storage->card, &storage->lower);
    if (err != ESP_OK) {
        demo_storage_deinit(storage);
        return err;
    }

    size_t dma_alignment = 0;
    err = esp_cache_get_alignment(MALLOC_CAP_INTERNAL, &dma_alignment);
    if (err != ESP_OK || dma_alignment == 0 || dma_alignment > UINT32_MAX) {
        ESP_LOGE(TAG, "Could not determine SDMMC DMA alignment");
        demo_storage_deinit(storage);
        return err == ESP_OK ? ESP_ERR_INVALID_SIZE : err;
    }

    const esp_blockdev_geometry_t &geometry = storage->lower->geometry;
    if (geometry.read_size == 0 || geometry.read_size > UINT32_MAX) {
        ESP_LOGE(TAG, "Unsupported SD read block size: %u", static_cast<unsigned>(geometry.read_size));
        demo_storage_deinit(storage);
        return ESP_ERR_NOT_SUPPORTED;
    }

    lwext4_port_bdl_config_t adapter_config = {};
    adapter_config.physical_block_size = static_cast<uint32_t>(geometry.read_size);
    adapter_config.buffer_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
    adapter_config.buffer_alignment = static_cast<uint32_t>(dma_alignment);
    adapter_config.transfer_buffer_blocks = CONFIG_LWEXT4_DEMO_BDL_TRANSFER_BLOCKS;
    adapter_config.read_only = false;
    // The SDMMC BDL completes writes synchronously; its sync operation is a no-op.
    adapter_config.sync_after_write = false;
    adapter_config.lower_device_supports_rewrite = true;

    err = lwext4_port_bdl_create(storage->lower, &adapter_config, &storage->adapter);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "lwext4 BDL adapter creation failed: %s", esp_err_to_name(err));
        demo_storage_deinit(storage);
        return err;
    }

    int rc = ext4_device_register(lwext4_port_bdl_get(storage->adapter), DEVICE_NAME);
    if (rc != EOK) {
        ESP_LOGE(TAG, "ext4_device_register failed: lwext4 rc=%d", rc);
        demo_storage_deinit(storage);
        return ESP_FAIL;
    }
    storage->device_registered = true;

#if CONFIG_LWEXT4_DEMO_ALWAYS_FORMAT
    err = format_filesystem(storage);
#if CONFIG_LWEXT4_DEMO_FORMAT_ONLY
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Format-only mode completed; the new filesystem was not mounted");
        return ESP_OK;
    }
#else
    if (err == ESP_OK) {
        err = mount_filesystem(storage);
    }
#endif
#else
    err = mount_filesystem(storage);
    if (err != ESP_OK) {
#if CONFIG_LWEXT4_DEMO_FORMAT_IF_MOUNT_FAILED
        // Clear any partially mounted state before invoking the formatter.
        esp_err_t cleanup_err = unmount_filesystem(storage);
        if (cleanup_err != ESP_OK) {
            demo_storage_deinit(storage);
            return cleanup_err;
        }
        err = format_filesystem(storage);
        if (err == ESP_OK) {
            err = mount_filesystem(storage);
        }
#else
        ESP_LOGE(TAG, "Mount failed. Enable CONFIG_LWEXT4_DEMO_FORMAT_IF_MOUNT_FAILED "
                      "only if erasing the whole card is acceptable");
#endif
    }
#endif

    if (err != ESP_OK) {
        demo_storage_deinit(storage);
        return err;
    }

    ESP_LOGI(TAG, "Mounted ext filesystem at %s (lwext4 mount %s)", VFS_BASE_PATH, LWEXT4_MOUNT_POINT);
    return ESP_OK;
}

esp_err_t demo_storage_checkpoint(demo_storage *storage)
{
    if (storage == nullptr || !storage->mounted || storage->adapter == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = lwext4_result("ext4_cache_flush", ext4_cache_flush(LWEXT4_MOUNT_POINT));
    if (err != ESP_OK) {
        return err;
    }
    return lwext4_port_bdl_sync(storage->adapter);
}

esp_err_t demo_storage_remount(demo_storage *storage)
{
    if (storage == nullptr || !storage->mounted) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = unmount_filesystem(storage);
    if (err != ESP_OK) {
        return err;
    }
    err = mount_filesystem(storage);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Unmount/remount cycle completed");
    }
    return err;
}

esp_err_t demo_storage_deinit(demo_storage *storage)
{
    if (storage == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t first_error = unmount_filesystem(storage);

    if (storage->device_registered) {
        esp_err_t err = lwext4_result("ext4_device_unregister", ext4_device_unregister(DEVICE_NAME));
        if (err == ESP_OK) {
            storage->device_registered = false;
        } else if (first_error == ESP_OK) {
            first_error = err;
        }
    }

    if (storage->adapter != nullptr && !storage->device_registered) {
        esp_err_t err = lwext4_port_bdl_destroy(storage->adapter);
        if (err == ESP_OK) {
            storage->adapter = nullptr;
        } else if (first_error == ESP_OK) {
            first_error = err;
        }
    }

    if (storage->lower != nullptr && storage->adapter == nullptr) {
        esp_err_t err = storage->lower->ops->release(storage->lower);
        if (err == ESP_OK) {
            storage->lower = nullptr;
        } else if (first_error == ESP_OK) {
            first_error = err;
        }
    }

    if (storage->host_initialized && storage->lower == nullptr) {
        esp_err_t err;
        if (storage->slot_initialized && (storage->host.flags & SDMMC_HOST_FLAG_DEINIT_ARG) != 0) {
            err = storage->host.deinit_p(storage->host.slot);
        } else if (storage->slot_initialized) {
            err = storage->host.deinit();
        } else {
            // Slot initialization did not complete, so force-release the host.
            err = sdmmc_host_deinit();
        }
        if (err == ESP_OK) {
            storage->slot_initialized = false;
            storage->host_initialized = false;
        } else if (first_error == ESP_OK) {
            first_error = err;
        }
    }
    return first_error;
}
