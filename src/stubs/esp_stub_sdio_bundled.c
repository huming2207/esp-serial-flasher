// SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
// SPDX-License-Identifier: Apache-2.0 OR MIT

// auto-generated from esp-flasher-stub v1.2.1
// Source: https://github.com/espressif/esp-flasher-stub/releases/tag/v1.2.1

#include "esp_loader.h"

static const esp_stub_t *sdio_bundled_provider(esp_loader_t *loader,
        target_chip_t chip, void *ctx)
{
    (void)loader;
    (void)ctx;

    switch (chip) {
    case ESP32C5_CHIP:
        return &esp_stub_esp32c5;
    case ESP32C6_CHIP:
        return &esp_stub_esp32c6;
    default:
        return NULL;
    }
}

esp_loader_error_t esp_loader_init_sdio(esp_loader_t *loader, esp_loader_port_t *port)
{
    return esp_loader_init_sdio_with_stub_provider(loader, port,
            sdio_bundled_provider, NULL);
}
