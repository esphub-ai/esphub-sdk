# EspHub SDK

`eh_agent` is the device side of the [EspHub](https://github.com/esphub-ai/esphub) protocol, packaged as an ESP-IDF component. An application links it and calls `eh_agent_start()`. The SDK then connects to the Hub, reports status and events, accepts commands, and enters the EspHub Bootloader for OTA. The public API is in `include/eh_agent.h`, and `Kconfig` lists the options.

```c
#include "eh_agent.h"

void app_main(void)
{
    ESP_ERROR_CHECK(eh_agent_start());
    // Start the application here.
}
```

Supported ESP-IDF: 5.4 and later. On ESP-IDF 6, cJSON and MQTT come from the component registry, and the app must enable `CONFIG_MBEDTLS_X509_CREATE_C` and `CONFIG_MBEDTLS_X509_CSR_WRITE_C` because mbedTLS 4 leaves the CSR writer off.

## Use it in a project

The repository root is the component. ESP-IDF names a component after its directory, so check it out as `eh_agent`, then `REQUIRES eh_agent`. Pin a release tag (`v<EH_SDK_VERSION>`).

With CMake, before `project()` in the top-level `CMakeLists.txt`:

```cmake
include(FetchContent)
FetchContent_Populate(eh_agent
    GIT_REPOSITORY https://github.com/esphub-ai/esphub-sdk.git
    GIT_TAG v8.2.0
    SOURCE_DIR ${CMAKE_BINARY_DIR}/eh_agent)
list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_BINARY_DIR}/eh_agent)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
```

With the ESP-IDF component manager, in `main/idf_component.yml`:

```yaml
dependencies:
  eh_agent:
    git: https://github.com/esphub-ai/esphub-sdk.git
    version: v8.2.0
```

## Versions

`EH_SDK_VERSION` in `include/eh_agent.h` is the version devices report to the Hub. Bump it in the change that alters the SDK: patch for fixes, minor for compatible additions or removals of unused API, major for breaking API changes. After merge, tag the commit `v<version>`. CI checks that the tag matches.

## Tests

- `npm test` compiles SDK sources on the host against small ESP-IDF stand-ins. It needs Node.js 24, a C compiler, `pkg-config` and the cJSON development package.
- `tests/fixtures/agent-qemu/run.py` builds a probe app with ESP-IDF 5.4.1 and runs it in QEMU until the UART reports PASS. CI runs it on esp32s3, and also builds the probe with ESP-IDF 6.1.1.
