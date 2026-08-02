/*
 * SPDX-License-Identifier: CC0-1.0
 */

#include "demo_tests.hpp"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lwext4.h"
#include "esp_timer.h"
#include "sdkconfig.h"

namespace
{

    constexpr char TAG[] = "demo_tests";
    constexpr char TEST_DIR[] = "/sd/lwext4_demo";
    constexpr char BENCHMARK_FILE[] = "/sd/lwext4_demo/benchmark.bin";
    constexpr size_t IO_ALIGNMENT = 64;

    struct stress_file {
        uint8_t *data;
        size_t length;
        bool exists;
    };

    uint32_t next_random(uint32_t *state)
    {
        uint32_t value = *state;
        value ^= value << 13;
        value ^= value >> 17;
        value ^= value << 5;
        *state = value;
        return value;
    }

    uint8_t pattern_byte(uint64_t offset, uint32_t seed)
    {
        uint32_t value = static_cast<uint32_t>(offset) ^ seed;
        value ^= value >> 16;
        value *= 0x7feb352dU;
        value ^= value >> 15;
        value *= 0x846ca68bU;
        value ^= value >> 16;
        return static_cast<uint8_t>(value);
    }

    void fill_pattern(uint8_t *buffer, size_t length, uint64_t offset, uint32_t seed)
    {
        for (size_t i = 0; i < length; ++i) {
            buffer[i] = pattern_byte(offset + i, seed);
        }
    }

    bool verify_pattern(const uint8_t *buffer, size_t length, uint64_t offset, uint32_t seed)
    {
        for (size_t i = 0; i < length; ++i) {
            if (buffer[i] != pattern_byte(offset + i, seed)) {
                ESP_LOGE(TAG, "Data mismatch at byte %" PRIu64, offset + static_cast<uint64_t>(i));
                return false;
            }
        }
        return true;
    }

    esp_err_t write_all(int fd, const uint8_t *buffer, size_t length)
    {
        size_t done = 0;
        while (done < length) {
            ssize_t written = write(fd, buffer + done, length - done);
            if (written < 0) {
                ESP_LOGE(TAG, "write failed: errno=%d", errno);
                return ESP_FAIL;
            }
            if (written == 0) {
                return ESP_FAIL;
            }
            done += static_cast<size_t>(written);
        }
        return ESP_OK;
    }

    esp_err_t read_all(int fd, uint8_t *buffer, size_t length)
    {
        size_t done = 0;
        while (done < length) {
            ssize_t count = read(fd, buffer + done, length - done);
            if (count < 0) {
                ESP_LOGE(TAG, "read failed: errno=%d", errno);
                return ESP_FAIL;
            }
            if (count == 0) {
                ESP_LOGE(TAG, "Unexpected EOF");
                return ESP_ERR_INVALID_SIZE;
            }
            done += static_cast<size_t>(count);
        }
        return ESP_OK;
    }

    double mib_per_second(uint64_t bytes, int64_t elapsed_us)
    {
        if (elapsed_us <= 0) {
            return 0.0;
        }
        return (static_cast<double>(bytes) * 1000000.0) / (static_cast<double>(elapsed_us) * 1024.0 * 1024.0);
    }

    esp_err_t prepare_test_directory()
    {
        struct stat st = {};
        if (stat(TEST_DIR, &st) == 0) {
            if (!S_ISDIR(st.st_mode)) {
                ESP_LOGE(TAG, "%s exists but is not a directory", TEST_DIR);
                return ESP_ERR_INVALID_STATE;
            }
            esp_err_t err = esp_vfs_lwext4_rmdir_recurse(TEST_DIR);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Could not clear test directory: %s", esp_err_to_name(err));
                return err;
            }
        } else if (errno != ENOENT) {
            ESP_LOGE(TAG, "stat(%s) failed: errno=%d", TEST_DIR, errno);
            return ESP_FAIL;
        }

        if (mkdir(TEST_DIR, 0775) != 0) {
            ESP_LOGE(TAG, "mkdir(%s) failed: errno=%d", TEST_DIR, errno);
            return ESP_FAIL;
        }
        return ESP_OK;
    }

    esp_err_t run_sequential_benchmark(demo_storage *storage)
    {
        constexpr uint32_t seed = 0x13579bdfU;
        const size_t total_size = CONFIG_LWEXT4_DEMO_BENCHMARK_SIZE_KIB * 1024U;
        const size_t chunk_size = CONFIG_LWEXT4_DEMO_BENCHMARK_CHUNK_KIB * 1024U;
        auto *buffer =
            static_cast<uint8_t *>(heap_caps_aligned_alloc(IO_ALIGNMENT, chunk_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buffer == nullptr) {
            ESP_LOGE(TAG, "Could not allocate %u-byte benchmark buffer in PSRAM", static_cast<unsigned>(chunk_size));
            return ESP_ERR_NO_MEM;
        }

        int fd = open(BENCHMARK_FILE, O_CREAT | O_TRUNC | O_RDWR, 0664);
        if (fd < 0) {
            heap_caps_free(buffer);
            ESP_LOGE(TAG, "open benchmark file failed: errno=%d", errno);
            return ESP_FAIL;
        }

        int64_t write_elapsed_us = 0;
        esp_err_t err = ESP_OK;
        for (size_t offset = 0; offset < total_size && err == ESP_OK; offset += chunk_size) {
            size_t count = std::min(chunk_size, total_size - offset);
            fill_pattern(buffer, count, offset, seed);
            int64_t write_start = esp_timer_get_time();
            err = write_all(fd, buffer, count);
            write_elapsed_us += esp_timer_get_time() - write_start;
        }
        int64_t durability_start = esp_timer_get_time();
        if (err == ESP_OK && fsync(fd) != 0) {
            ESP_LOGE(TAG, "fsync failed: errno=%d", errno);
            err = ESP_FAIL;
        }
        if (err == ESP_OK) {
            err = demo_storage_checkpoint(storage);
        }
        int64_t durable_done = esp_timer_get_time();
        int64_t durable_write_elapsed_us = write_elapsed_us + durable_done - durability_start;

        if (close(fd) != 0 && err == ESP_OK) {
            err = ESP_FAIL;
        }
        fd = -1;
        if (err == ESP_OK) {
            err = demo_storage_remount(storage);
        }
        if (err == ESP_OK) {
            fd = open(BENCHMARK_FILE, O_RDONLY);
            if (fd < 0) {
                err = ESP_FAIL;
            }
        }
        int64_t read_elapsed_us = 0;
        int64_t verify_elapsed_us = 0;
        for (size_t offset = 0; offset < total_size && err == ESP_OK; offset += chunk_size) {
            size_t count = std::min(chunk_size, total_size - offset);
            int64_t read_start = esp_timer_get_time();
            err = read_all(fd, buffer, count);
            read_elapsed_us += esp_timer_get_time() - read_start;
            if (err == ESP_OK) {
                int64_t verify_start = esp_timer_get_time();
                if (!verify_pattern(buffer, count, offset, seed)) {
                    err = ESP_ERR_INVALID_CRC;
                }
                verify_elapsed_us += esp_timer_get_time() - verify_start;
            }
        }

        if (fd >= 0 && close(fd) != 0 && err == ESP_OK) {
            err = ESP_FAIL;
        }
        heap_caps_free(buffer);

        if (err == ESP_OK) {
            ESP_LOGI(TAG,
                     "Sequential: write %.2f MiB/s, durable write %.2f MiB/s, "
                     "read %.2f MiB/s, verify %.2f MiB/s (%u KiB)",
                     mib_per_second(total_size, write_elapsed_us), mib_per_second(total_size, durable_write_elapsed_us),
                     mib_per_second(total_size, read_elapsed_us), mib_per_second(total_size, verify_elapsed_us),
                     static_cast<unsigned>(total_size / 1024U));
        }
        return err;
    }

    esp_err_t run_random_benchmark(demo_storage *storage)
    {
        constexpr size_t block_size = 4096;
        const size_t file_size = CONFIG_LWEXT4_DEMO_BENCHMARK_SIZE_KIB * 1024U;
        const size_t block_count = file_size / block_size;
        const size_t operation_count = CONFIG_LWEXT4_DEMO_RANDOM_IO_OPERATIONS;
        if (block_count == 0) {
            return ESP_ERR_INVALID_SIZE;
        }

        auto *buffer =
            static_cast<uint8_t *>(heap_caps_aligned_alloc(IO_ALIGNMENT, block_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        auto *block_seeds =
            static_cast<uint32_t *>(heap_caps_malloc(block_count * sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buffer == nullptr || block_seeds == nullptr) {
            heap_caps_free(buffer);
            heap_caps_free(block_seeds);
            return ESP_ERR_NO_MEM;
        }
        for (size_t i = 0; i < block_count; ++i) {
            block_seeds[i] = 0x13579bdfU;
        }

        int fd = open(BENCHMARK_FILE, O_RDWR);
        if (fd < 0) {
            heap_caps_free(buffer);
            heap_caps_free(block_seeds);
            return ESP_FAIL;
        }

        uint32_t random_state = 0x2468ace1U;
        int64_t start = esp_timer_get_time();
        esp_err_t err = ESP_OK;
        for (size_t i = 0; i < operation_count && err == ESP_OK; ++i) {
            size_t block = next_random(&random_state) % block_count;
            block_seeds[block] = next_random(&random_state);
            off_t offset = static_cast<off_t>(block * block_size);
            fill_pattern(buffer, block_size, offset, block_seeds[block]);
            ssize_t count = pwrite(fd, buffer, block_size, offset);
            if (count != static_cast<ssize_t>(block_size)) {
                ESP_LOGE(TAG, "random pwrite failed: count=%d errno=%d", static_cast<int>(count), errno);
                err = ESP_FAIL;
            }
        }
        if (err == ESP_OK && fsync(fd) != 0) {
            err = ESP_FAIL;
        }
        if (err == ESP_OK) {
            err = demo_storage_checkpoint(storage);
        }
        int64_t write_done = esp_timer_get_time();

        if (close(fd) != 0 && err == ESP_OK) {
            err = ESP_FAIL;
        }
        fd = -1;
        if (err == ESP_OK) {
            err = demo_storage_remount(storage);
        }
        if (err == ESP_OK) {
            fd = open(BENCHMARK_FILE, O_RDONLY);
            if (fd < 0) {
                err = ESP_FAIL;
            }
        }
        int64_t read_start = esp_timer_get_time();
        for (size_t i = 0; i < operation_count && err == ESP_OK; ++i) {
            size_t block = next_random(&random_state) % block_count;
            off_t offset = static_cast<off_t>(block * block_size);
            ssize_t count = pread(fd, buffer, block_size, offset);
            if (count != static_cast<ssize_t>(block_size) || !verify_pattern(buffer, block_size, offset, block_seeds[block])) {
                err = ESP_ERR_INVALID_CRC;
            }
        }
        int64_t read_done = esp_timer_get_time();

        if (fd >= 0) {
            close(fd);
        }
        heap_caps_free(buffer);
        heap_caps_free(block_seeds);

        if (err == ESP_OK) {
            double write_iops = static_cast<double>(operation_count) * 1000000.0 / static_cast<double>(write_done - start);
            double read_iops = static_cast<double>(operation_count) * 1000000.0 / static_cast<double>(read_done - read_start);
            ESP_LOGI(TAG, "Random 4 KiB: durable write %.1f IOPS, verified read %.1f IOPS", write_iops, read_iops);
        }
        return err;
    }

#if CONFIG_LWEXT4_DEMO_RUN_EXTENT_DEPTH_TEST
    esp_err_t verify_extent_depth_file(const char *path, uint32_t seed, uint8_t *buffer, size_t block_count)
    {
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            ESP_LOGE(TAG, "Extent-depth verify open failed: path=%s errno=%d", path, errno);
            return ESP_FAIL;
        }

        esp_err_t err = ESP_OK;
        constexpr size_t block_size = 4096;
        for (size_t block = 0; block < block_count && err == ESP_OK; ++block) {
            uint64_t offset = static_cast<uint64_t>(block) * block_size;
            err = read_all(fd, buffer, block_size);
            if (err == ESP_OK && !verify_pattern(buffer, block_size, offset, seed)) {
                ESP_LOGE(TAG, "Extent-depth data mismatch: path=%s block=%u", path, static_cast<unsigned>(block));
                err = ESP_ERR_INVALID_CRC;
            }
        }

        uint8_t extra = 0;
        if (err == ESP_OK && read(fd, &extra, 1) != 0) {
            ESP_LOGE(TAG, "Extent-depth file has an unexpected trailing byte: %s", path);
            err = ESP_ERR_INVALID_SIZE;
        }
        if (close(fd) != 0 && err == ESP_OK) {
            err = ESP_FAIL;
        }
        return err;
    }

    esp_err_t run_extent_depth_test(demo_storage *storage)
    {
        constexpr char file_a[] = "/sd/lwext4_demo/extent_depth_a.bin";
        constexpr char file_b[] = "/sd/lwext4_demo/extent_depth_b.bin";
        constexpr uint32_t seed_a = 0xa1b2c3d4U;
        constexpr uint32_t seed_b = 0xb1c2d3e4U;
        constexpr size_t block_size = 4096;
        const size_t block_count = CONFIG_LWEXT4_DEMO_EXTENT_DEPTH_BLOCKS;

        auto *buffer =
            static_cast<uint8_t *>(heap_caps_aligned_alloc(IO_ALIGNMENT, block_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buffer == nullptr) {
            return ESP_ERR_NO_MEM;
        }

        int fd_a = open(file_a, O_CREAT | O_TRUNC | O_WRONLY, 0664);
        int fd_b = open(file_b, O_CREAT | O_TRUNC | O_WRONLY, 0664);
        esp_err_t err = (fd_a >= 0 && fd_b >= 0) ? ESP_OK : ESP_FAIL;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Extent-depth file open failed: errno=%d", errno);
        }

        int64_t start = esp_timer_get_time();
        for (size_t block = 0; block < block_count && err == ESP_OK; ++block) {
            uint64_t offset = static_cast<uint64_t>(block) * block_size;
            fill_pattern(buffer, block_size, offset, seed_a);
            err = write_all(fd_a, buffer, block_size);
            if (err == ESP_OK) {
                fill_pattern(buffer, block_size, offset, seed_b);
                err = write_all(fd_b, buffer, block_size);
            }
        }

        if (err == ESP_OK && (fsync(fd_a) != 0 || fsync(fd_b) != 0)) {
            ESP_LOGE(TAG, "Extent-depth fsync failed: errno=%d", errno);
            err = ESP_FAIL;
        }
        if (fd_a >= 0 && close(fd_a) != 0 && err == ESP_OK) {
            err = ESP_FAIL;
        }
        if (fd_b >= 0 && close(fd_b) != 0 && err == ESP_OK) {
            err = ESP_FAIL;
        }

        if (err == ESP_OK) {
            err = demo_storage_checkpoint(storage);
        }
        if (err == ESP_OK) {
            err = demo_storage_remount(storage);
        }
        if (err == ESP_OK) {
            err = verify_extent_depth_file(file_a, seed_a, buffer, block_count);
        }
        if (err == ESP_OK) {
            err = verify_extent_depth_file(file_b, seed_b, buffer, block_count);
        }
        heap_caps_free(buffer);

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Extent depth: two files of %u x 4 KiB verified after remount in %.2f s",
                     static_cast<unsigned>(block_count), static_cast<double>(esp_timer_get_time() - start) / 1000000.0);
        }
        return err;
    }
#endif

    void stress_path(size_t index, char *path, size_t path_size)
    {
        snprintf(path, path_size, "%s/stress_%02u.bin", TEST_DIR, static_cast<unsigned>(index));
    }

    esp_err_t verify_stress_files(const stress_file *files, size_t file_count, uint8_t *scratch, size_t scratch_size)
    {
        char path[96];
        for (size_t i = 0; i < file_count; ++i) {
            stress_path(i, path, sizeof(path));
            struct stat st = {};
            if (!files[i].exists) {
                if (stat(path, &st) == 0 || errno != ENOENT) {
                    ESP_LOGE(TAG, "Absent model file unexpectedly exists: %s", path);
                    return ESP_ERR_INVALID_STATE;
                }
                continue;
            }
            if (stat(path, &st) != 0 || st.st_size != static_cast<off_t>(files[i].length)) {
                ESP_LOGE(TAG, "Size mismatch for %s", path);
                return ESP_ERR_INVALID_SIZE;
            }

            int fd = open(path, O_RDONLY);
            if (fd < 0) {
                return ESP_FAIL;
            }
            size_t offset = 0;
            while (offset < files[i].length) {
                size_t count = std::min(scratch_size, files[i].length - offset);
                esp_err_t err = read_all(fd, scratch, count);
                if (err != ESP_OK || memcmp(scratch, files[i].data + offset, count) != 0) {
                    ESP_LOGE(TAG, "Stress data mismatch: %s offset=%u", path, static_cast<unsigned>(offset));
                    close(fd);
                    return ESP_ERR_INVALID_CRC;
                }
                offset += count;
            }
            uint8_t extra = 0;
            if (read(fd, &extra, 1) != 0) {
                close(fd);
                return ESP_ERR_INVALID_SIZE;
            }
            close(fd);
        }
        return ESP_OK;
    }

    esp_err_t stress_rewrite(stress_file *file, const char *path, size_t max_size, uint32_t *random_state)
    {
        size_t length = next_random(random_state) % (max_size + 1U);
        for (size_t i = 0; i < length; ++i) {
            file->data[i] = static_cast<uint8_t>(next_random(random_state));
        }
        int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0664);
        if (fd < 0) {
            return ESP_FAIL;
        }
        esp_err_t err = write_all(fd, file->data, length);
        if (close(fd) != 0 && err == ESP_OK) {
            err = ESP_FAIL;
        }
        if (err == ESP_OK) {
            file->length = length;
            file->exists = true;
        }
        return err;
    }

    esp_err_t stress_patch(stress_file *file, const char *path, size_t max_size, uint32_t *random_state)
    {
        if (!file->exists) {
            return stress_rewrite(file, path, max_size, random_state);
        }
        size_t offset = next_random(random_state) % (max_size + 1U);
        size_t room = max_size - offset;
        if (room == 0) {
            return ESP_OK;
        }
        size_t length = (next_random(random_state) % std::min(room, static_cast<size_t>(1024))) + 1U;
        if (offset > file->length) {
            memset(file->data + file->length, 0, offset - file->length);
        }
        for (size_t i = 0; i < length; ++i) {
            file->data[offset + i] = static_cast<uint8_t>(next_random(random_state));
        }

        int fd = open(path, O_WRONLY);
        if (fd < 0) {
            ESP_LOGE(TAG, "Stress patch open failed: path=%s errno=%d", path, errno);
            return ESP_FAIL;
        }
        ssize_t count = pwrite(fd, file->data + offset, length, static_cast<off_t>(offset));
        int saved_errno = errno;
        int close_result = close(fd);
        if (count != static_cast<ssize_t>(length)) {
            ESP_LOGE(TAG, "Stress patch pwrite failed: path=%s offset=%u length=%u result=%d errno=%d", path,
                     static_cast<unsigned>(offset), static_cast<unsigned>(length), static_cast<int>(count), saved_errno);
            return ESP_FAIL;
        }
        if (close_result != 0) {
            ESP_LOGE(TAG, "Stress patch close failed: path=%s errno=%d", path, errno);
            return ESP_FAIL;
        }
        file->length = std::max(file->length, offset + length);
        return ESP_OK;
    }

    esp_err_t stress_truncate(stress_file *file, const char *path, size_t max_size, uint32_t *random_state)
    {
        if (!file->exists) {
            return stress_rewrite(file, path, max_size, random_state);
        }
        size_t new_length = next_random(random_state) % (max_size + 1U);
        if (new_length > file->length) {
            memset(file->data + file->length, 0, new_length - file->length);
        }
        if (truncate(path, static_cast<off_t>(new_length)) != 0) {
            return ESP_FAIL;
        }
        file->length = new_length;
        return ESP_OK;
    }

    esp_err_t stress_append(stress_file *file, const char *path, size_t max_size, uint32_t *random_state)
    {
        if (!file->exists) {
            return stress_rewrite(file, path, max_size, random_state);
        }
        size_t room = max_size - file->length;
        size_t length = std::min(room, static_cast<size_t>((next_random(random_state) % 512U) + 1U));
        if (length == 0) {
            return ESP_OK;
        }
        for (size_t i = 0; i < length; ++i) {
            file->data[file->length + i] = static_cast<uint8_t>(next_random(random_state));
        }
        int fd = open(path, O_WRONLY | O_APPEND);
        if (fd < 0) {
            return ESP_FAIL;
        }
        esp_err_t err = write_all(fd, file->data + file->length, length);
        close(fd);
        if (err == ESP_OK) {
            file->length += length;
        }
        return err;
    }

    esp_err_t run_stress_test(demo_storage *storage)
    {
        const size_t file_count = CONFIG_LWEXT4_DEMO_STRESS_FILE_COUNT;
        const size_t max_size = CONFIG_LWEXT4_DEMO_STRESS_MAX_FILE_KIB * 1024U;
        auto *files =
            static_cast<stress_file *>(heap_caps_calloc(file_count, sizeof(stress_file), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        auto *model = static_cast<uint8_t *>(heap_caps_calloc(file_count, max_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        constexpr size_t scratch_size = 4096;
        auto *scratch = static_cast<uint8_t *>(heap_caps_malloc(scratch_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (files == nullptr || model == nullptr || scratch == nullptr) {
            heap_caps_free(files);
            heap_caps_free(model);
            heap_caps_free(scratch);
            return ESP_ERR_NO_MEM;
        }
        for (size_t i = 0; i < file_count; ++i) {
            files[i].data = model + i * max_size;
        }

        uint32_t random_state = CONFIG_LWEXT4_DEMO_STRESS_SEED;
        esp_err_t err = ESP_OK;
        char path[96];
        char other_path[96];
        int64_t start = esp_timer_get_time();
        for (size_t operation = 1; operation <= CONFIG_LWEXT4_DEMO_STRESS_OPERATIONS && err == ESP_OK; ++operation) {
            size_t index = next_random(&random_state) % file_count;
            stress_path(index, path, sizeof(path));
            unsigned operation_kind = next_random(&random_state) % 6U;
            const char *operation_name = nullptr;
            switch (operation_kind) {
            case 0:
                operation_name = "rewrite";
                err = stress_rewrite(&files[index], path, max_size, &random_state);
                break;
            case 1:
                operation_name = "patch";
                err = stress_patch(&files[index], path, max_size, &random_state);
                break;
            case 2:
                operation_name = "truncate";
                err = stress_truncate(&files[index], path, max_size, &random_state);
                break;
            case 3:
                operation_name = "append";
                err = stress_append(&files[index], path, max_size, &random_state);
                break;
            case 4:
                operation_name = "unlink";
                if (files[index].exists) {
                    if (unlink(path) != 0) {
                        err = ESP_FAIL;
                    } else {
                        files[index].exists = false;
                        files[index].length = 0;
                    }
                }
                break;
            case 5: {
                operation_name = "rename";
                size_t destination = next_random(&random_state) % file_count;
                if (destination != index && files[index].exists) {
                    stress_path(destination, other_path, sizeof(other_path));
                    if (rename(path, other_path) != 0) {
                        err = ESP_FAIL;
                    } else {
                        memcpy(files[destination].data, files[index].data, files[index].length);
                        files[destination].length = files[index].length;
                        files[destination].exists = true;
                        files[index].length = 0;
                        files[index].exists = false;
                    }
                }
                break;
            }
            }

            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Stress operation %u failed: op=%s file=%u path=%s errno=%d", static_cast<unsigned>(operation),
                         operation_name, static_cast<unsigned>(index), path, errno);
                break;
            }

            if (operation % CONFIG_LWEXT4_DEMO_STRESS_VERIFY_INTERVAL == 0) {
                err = demo_storage_checkpoint(storage);
                if (err == ESP_OK) {
                    err = verify_stress_files(files, file_count, scratch, scratch_size);
                }
            }

#if CONFIG_LWEXT4_DEMO_STRESS_REMOUNT_INTERVAL > 0
            if (err == ESP_OK && operation % CONFIG_LWEXT4_DEMO_STRESS_REMOUNT_INTERVAL == 0) {
                err = demo_storage_remount(storage);
                if (err == ESP_OK) {
                    err = verify_stress_files(files, file_count, scratch, scratch_size);
                }
            }
#endif
        }

        if (err == ESP_OK) {
            err = demo_storage_checkpoint(storage);
        }
        if (err == ESP_OK) {
            err = verify_stress_files(files, file_count, scratch, scratch_size);
        }
        int64_t done = esp_timer_get_time();

        heap_caps_free(scratch);
        heap_caps_free(model);
        heap_caps_free(files);

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Stress: %u operations passed in %.2f s (seed=0x%08" PRIx32 ")", CONFIG_LWEXT4_DEMO_STRESS_OPERATIONS,
                     static_cast<double>(done - start) / 1000000.0, static_cast<uint32_t>(CONFIG_LWEXT4_DEMO_STRESS_SEED));
        }
        return err;
    }

} // namespace

esp_err_t demo_run_tests(demo_storage *storage)
{
    if (storage == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = prepare_test_directory();

#if CONFIG_LWEXT4_DEMO_RUN_SPEED_TEST
    if (err == ESP_OK) {
        err = run_sequential_benchmark(storage);
    }
    if (err == ESP_OK) {
        err = run_random_benchmark(storage);
    }
#endif

#if CONFIG_LWEXT4_DEMO_RUN_EXTENT_DEPTH_TEST
    if (err == ESP_OK) {
        err = run_extent_depth_test(storage);
    }
#endif

#if CONFIG_LWEXT4_DEMO_RUN_STRESS_TEST
    if (err == ESP_OK) {
        err = run_stress_test(storage);
    }
#endif
    return err;
}
