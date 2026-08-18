/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_loader.h"
#include "linux_port.h"

#define INITIAL_BAUD_RATE 115200U
#define DEFAULT_BENCHMARK_BAUD_RATE 3000000U
#define FLASH_OFFSET 0x10000U
#define DEFAULT_IMAGE_SIZE (1024U * 1024U)
#define DEFAULT_BLOCK_SIZE 0x4000U
#define DEFAULT_ITERATIONS 5U

extern const esp_stub_t esp_stub_esp32s3_software;
extern const esp_stub_t esp_stub_esp32s3_uhci;

typedef struct {
    const esp_stub_t *stub;
} provider_ctx_t;

typedef struct {
    double erase_seconds;
    double write_seconds;
} sample_t;

static double monotonic_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static const esp_stub_t *benchmark_provider(esp_loader_t *loader, target_chip_t chip, void *ctx)
{
    (void)loader;
    provider_ctx_t *provider = ctx;
    return chip == ESP32S3_CHIP ? provider->stub : NULL;
}

static void fill_test_image(uint8_t *data, size_t size)
{
    uint32_t state = 0x6d2b79f5U;
    for (size_t i = 0; i < size; ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        data[i] = (uint8_t)state;
    }
}

static bool run_sample(const char *device, const char *label, const esp_stub_t *stub,
                       const uint8_t *image, uint32_t image_size, uint32_t block_size,
                       uint32_t baud_rate, sample_t *sample)
{
    esp_loader_port_ops_t uart_ops = linux_uart_ops;
    uart_ops.log = NULL;
    uart_ops.log_hex = NULL;
    linux_port_t port = {
        .port.ops = &uart_ops,
        .device = device,
        .baudrate = INITIAL_BAUD_RATE,
        .gpio_mode = LINUX_GPIO_DTR_RTS,
    };
    esp_loader_t loader;
    bool initialized = false;
    bool success = false;

    esp_loader_error_t err = esp_loader_init_serial(&loader, &port.port);
    if (err != ESP_LOADER_SUCCESS) {
        fprintf(stderr, "%s: cannot open %s (error %d)\n", label, device, err);
        goto done;
    }
    initialized = true;

    provider_ctx_t provider = { .stub = stub };
    esp_loader_connect_args_t connect_args = ESP_LOADER_CONNECT_DEFAULT();
    err = esp_loader_connect_with_stub_provider(&loader, &connect_args,
            benchmark_provider, &provider);
    if (err != ESP_LOADER_SUCCESS) {
        fprintf(stderr, "%s: cannot connect with custom stub (error %d)\n", label, err);
        goto done;
    }

    if (esp_loader_get_target(&loader) != ESP32S3_CHIP) {
        fprintf(stderr, "%s: attached target is not ESP32-S3\n", label);
        goto done;
    }

    err = esp_loader_change_transmission_rate(&loader, baud_rate);
    if (err != ESP_LOADER_SUCCESS) {
        fprintf(stderr, "%s: cannot switch to %u baud (error %d)\n",
                label, baud_rate, err);
        goto done;
    }

    esp_loader_flash_cfg_t cfg = {
        .offset = FLASH_OFFSET,
        .image_size = image_size,
        .block_size = block_size,
        .skip_verify = true,
    };

    double start = monotonic_seconds();
    err = esp_loader_flash_start(&loader, &cfg);
    sample->erase_seconds = monotonic_seconds() - start;
    if (err != ESP_LOADER_SUCCESS) {
        fprintf(stderr, "%s: flash start/erase failed (error %d)\n", label, err);
        goto done;
    }

    start = monotonic_seconds();
    for (uint32_t offset = 0; offset < image_size; offset += block_size) {
        uint32_t remaining = image_size - offset;
        uint32_t size = remaining < block_size ? remaining : block_size;
        err = esp_loader_flash_write(&loader, &cfg, image + offset, size);
        if (err != ESP_LOADER_SUCCESS) {
            fprintf(stderr, "%s: flash write failed at 0x%" PRIx32 " (error %d)\n",
                    label, offset, err);
            goto done;
        }
    }
    sample->write_seconds = monotonic_seconds() - start;
    err = esp_loader_flash_finish(&loader, &cfg);
    if (err != ESP_LOADER_SUCCESS) {
        fprintf(stderr, "%s: flash finish failed (error %d)\n", label, err);
        goto done;
    }

    printf("%-8s erase=%7.3f s  write=%7.3f s  throughput=%7.1f KiB/s\n",
           label, sample->erase_seconds, sample->write_seconds,
           (double)image_size / 1024.0 / sample->write_seconds);
    success = true;

done:
    if (initialized) {
        (void)esp_loader_reset_target(&loader);
        esp_loader_deinit(&loader);
    }
    return success;
}

static int compare_double(const void *lhs, const void *rhs)
{
    const double a = *(const double *)lhs;
    const double b = *(const double *)rhs;
    return (a > b) - (a < b);
}

static double median_write_seconds(const sample_t *samples, uint32_t count)
{
    double *values = malloc(count * sizeof(*values));
    if (values == NULL) {
        return 0.0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        values[i] = samples[i].write_seconds;
    }
    qsort(values, count, sizeof(*values), compare_double);
    double median = count % 2U ? values[count / 2U]
                    : (values[count / 2U - 1U] + values[count / 2U]) / 2.0;
    free(values);
    return median;
}

static bool parse_u32(const char *text, uint32_t *value)
{
    char *end = NULL;
    errno = 0;
    unsigned long parsed = strtoul(text, &end, 0);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0 || parsed > UINT32_MAX) {
        return false;
    }
    *value = (uint32_t)parsed;
    return true;
}

static void print_usage(const char *program)
{
    fprintf(stderr,
            "Usage: %s --port <device> [--baud rate] [--iterations N] "
            "[--size bytes] [--block-size bytes]\n",
            program);
}

int main(int argc, char **argv)
{
    const char *device = NULL;
    uint32_t iterations = DEFAULT_ITERATIONS;
    uint32_t image_size = DEFAULT_IMAGE_SIZE;
    uint32_t block_size = DEFAULT_BLOCK_SIZE;
    uint32_t baud_rate = DEFAULT_BENCHMARK_BAUD_RATE;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            device = argv[++i];
        } else if (strcmp(argv[i], "--baud") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &baud_rate)) {
                print_usage(argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "--iterations") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &iterations)) {
                print_usage(argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &image_size)) {
                print_usage(argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "--block-size") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &block_size)) {
                print_usage(argv[0]);
                return 2;
            }
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }

    if (device == NULL || block_size > 0x4000U) {
        print_usage(argv[0]);
        return 2;
    }

    uint8_t *image = malloc(image_size);
    sample_t *software = calloc(iterations, sizeof(*software));
    sample_t *uhci = calloc(iterations, sizeof(*uhci));
    if (image == NULL || software == NULL || uhci == NULL) {
        fprintf(stderr, "Cannot allocate benchmark buffers\n");
        free(image);
        free(software);
        free(uhci);
        return 1;
    }
    fill_test_image(image, image_size);

    printf("ESP32-S3 stub benchmark: %u bytes, %u-byte blocks, %u baud, %u iterations\n",
           image_size, block_size, baud_rate, iterations);

    for (uint32_t i = 0; i < iterations; ++i) {
        printf("\nPair %u/%u\n", i + 1U, iterations);
        bool software_ok;
        bool uhci_ok;
        if ((i & 1U) == 0U) {
            software_ok = run_sample(device, "software", &esp_stub_esp32s3_software,
                                     image, image_size, block_size, baud_rate, &software[i]);
            uhci_ok = run_sample(device, "UHCI", &esp_stub_esp32s3_uhci,
                                 image, image_size, block_size, baud_rate, &uhci[i]);
        } else {
            uhci_ok = run_sample(device, "UHCI", &esp_stub_esp32s3_uhci,
                                 image, image_size, block_size, baud_rate, &uhci[i]);
            software_ok = run_sample(device, "software", &esp_stub_esp32s3_software,
                                     image, image_size, block_size, baud_rate, &software[i]);
        }
        if (!software_ok || !uhci_ok) {
            free(image);
            free(software);
            free(uhci);
            return 1;
        }
    }

    double software_median = median_write_seconds(software, iterations);
    double uhci_median = median_write_seconds(uhci, iterations);
    double improvement = (software_median / uhci_median - 1.0) * 100.0;
    printf("\nMedian payload-write results\n");
    printf("software: %7.3f s, %7.1f KiB/s\n", software_median,
           (double)image_size / 1024.0 / software_median);
    printf("UHCI:     %7.3f s, %7.1f KiB/s\n", uhci_median,
           (double)image_size / 1024.0 / uhci_median);
    printf("UHCI change: %+.2f%% throughput\n", improvement);

    free(image);
    free(software);
    free(uhci);
    return 0;
}
