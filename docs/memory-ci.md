# Memory CI

`tools/memory_ci.py` fails the build on three static mistakes. It does not flash a board and it does not run the firmware.

1. A flash or NVS write reachable from a task whose stack is in PSRAM. That is a task created with `xTaskCreateWithCaps` or `xTaskCreatePinnedToCoreWithCaps` when the caps include `MALLOC_CAP_SPIRAM`, or with a helper in this repo that creates a task that way.
2. `httpd_start`, an `mdns_*` function, an NVS write, or a TLS/HTTP client call (`esp_http_client_*`, `esp_tls_*`, `mbedtls_ssl_*`) reachable from a function registered with `esp_event_handler_register` or `esp_event_handler_instance_register` (including the `_with` forms). Those handlers run on `sys_evt`. In this project `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE` is 2304.
3. `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` or `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y` in `sdkconfig.defaults` or the resolved `sdkconfig` produced by the build (`sdkconfig` in the project directory, or `build/sdkconfig`).

Sinks are `nvs_set_*`, `nvs_commit`, `nvs_erase*`, `esp_partition_write`, `esp_partition_erase*`, `spi_flash_write*`, `spi_flash_erase*`, `spi_flash_read*`, `esp_flash_write*`, `esp_flash_erase*`, and `esp_flash_read*`. `spi_flash_read` / `esp_flash_read` are included because those APIs disable the cache. `spi_flash_cache_enabled` is not: it only reports status, and `__assert_func` calls it from ordinary FreeRTOS paths. A wrapper in this repo is not special-cased: if the task calls the wrapper and the wrapper calls a sink, the graph includes both edges.

The graph is the linked ELF (`xtensa-esp32s3-elf-objdump -d`, with `l32r`/`callx8` literal pools resolved for Xtensa long calls). When the build passed `-fcallgraph-info`, `.ci` files are read as well. A text search for `nvs_commit` is not the check. If the disassembly has no resolved calls, the script exits with an error instead of passing.

A call through a function pointer is not an edge. `storage_service::Defer(&fn, arg)` does not count as a call to `fn`: the storage task runs `fn` on its internal stack. A direct call on the PSRAM stack does count.

Stack sums from `-fstack-usage` (static frames in project functions versus the stack size at the create site) and new always-running internal-stack tasks (compared with `tools/memory_ci_baseline.txt`) are warnings. They do not fail the build. A task that reaches `vTaskDelete` or `vTaskDeleteWithCaps` is treated as one-shot and is not part of the baseline.

## Run

```sh
. $IDF_PATH/export.sh
export EXTRA_CFLAGS="-fcallgraph-info=su -fstack-usage"
export EXTRA_CXXFLAGS="-fcallgraph-info=su -fstack-usage"
idf.py build
python3 tools/memory_ci.py
```

ESP-IDF v5.5 applies `EXTRA_CFLAGS` and `EXTRA_CXXFLAGS` to the target build only. The GitHub Actions workflow uses the `espressif/idf:v5.5.4` image and sets the same variables. `python3 tools/memory_ci.py --self-test` checks the parser without a firmware image. `python3 tools/memory_ci.py --write-baseline` rewrites `tools/memory_ci_baseline.txt` from the current ELF.

## Allowlist

An exception is a comment in `main/` or `components/`:

```cpp
// memory-ci-allow: psram-flash Worker nvs_commit reason on one line
// memory-ci-allow: event-handler OnIpEvent httpd_start reason on one line
```

The first word is `psram-flash` or `event-handler`. The next word is the task or handler function name (`Worker`, not the FreeRTOS task name). The word after that is the sink, either exact (`nvs_commit`) or a prefix with a trailing star (`nvs_set_*`). One exception per comment. A comment that matches no finding warns. Do not allowlist a call that still runs on the PSRAM stack or on `sys_evt`.
