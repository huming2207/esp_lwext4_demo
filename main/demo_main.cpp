/*
 * SPDX-License-Identifier: CC0-1.0
 */

#include "demo_storage.hpp"
#include "demo_tests.hpp"

#include "esp_err.h"
#include "esp_log.h"
#include "sdkconfig.h"

namespace
{
    constexpr char TAG[] = "lwext4_demo";
}

extern "C" void app_main(void)
{
    // The mount borrows the card and adapter state after app_main returns.
    static demo_storage storage = {};

    esp_err_t err = demo_storage_init(&storage);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Storage initialization failed: %s", esp_err_to_name(err));
        return;
    }

#if CONFIG_LWEXT4_DEMO_FORMAT_ONLY
    err = demo_storage_deinit(&storage);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Format-only cleanup failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "Format-only run completed; no filesystem tests were started");
    return;
#endif

    err = demo_run_tests(&storage);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Demo failed: %s", esp_err_to_name(err));
#if CONFIG_LWEXT4_DEMO_UNMOUNT_AFTER_TESTS
        demo_storage_deinit(&storage);
#endif
        return;
    }

#if CONFIG_LWEXT4_DEMO_UNMOUNT_AFTER_TESTS
    err = demo_storage_deinit(&storage);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Storage deinitialization failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "All enabled tests passed; storage cleanly unmounted");
#else
    ESP_LOGI(TAG, "All enabled tests passed; filesystem remains mounted at %s", demo_storage_base_path());
#endif
}
