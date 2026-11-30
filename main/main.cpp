#include "app_shell.h"

#include "esp_err.h"
#include "log_capture.h"
#include "nvs_flash.h"

extern "C" void app_main(void)
{
    log_capture::Install();  // First: capture everything that follows, incl. boot failures.

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    app_shell::Run();
}
