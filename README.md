# EspHub SDK

`eh_agent` is the device side of the [EspHub](https://github.com/esphub-ai/esphub) protocol, packaged as an ESP-IDF component. An application links it and calls `eh_agent_start()`. The SDK then connects to the Hub, reports status and events, accepts commands, and enters the EspHub Bootloader for OTA. The public API is in `include/eh_agent.h`, and `Kconfig` lists the options.

To add EspHub to existing firmware, follow [docs/porting.md](docs/porting.md): call order, choosing a Wi-Fi mode, and the NVS, OTA and time rules.

`eh_agent_start()` never touches the Wi-Fi driver. The agent connects over whichever uplink (Wi-Fi station, Ethernet or PPP) obtains an IP address. An app without its own Wi-Fi code lets the SDK manage the station:

```c
#include "eh_agent.h"

void app_main(void)
{
    ESP_ERROR_CHECK(eh_agent_start());
    ESP_ERROR_CHECK(eh_manage_wifi());
    // Start the application here.
}
```

## Wi-Fi

The saved networks (up to `EH_WIFI_MAX`, most recently used first) are shared with the EspHub Bootloader. USB setup, BLE provisioning in the bootloader and the Hub's `wifi_add` tool write them.

- **SDK-managed.** `eh_manage_wifi()` initializes the driver and connects to the saved networks, visible ones strongest first, reconnecting with backoff. Call it from an application task after `eh_agent_start()` and before anything else initializes Wi-Fi.
- **App-managed.** Firmware with its own Wi-Fi stack does not call `eh_manage_wifi()`. It reads the saved networks with `eh_wifi_list()` and hands them to its own connection code, and can change them with `eh_wifi_add()` and `eh_wifi_remove()`. When the app's station obtains an IP address, the agent reads the network with `esp_wifi_get_config()` and saves it if it is new or its password changed, so the bootloader can reach the Hub for OTA with the same credentials. Networks without a passphrase are saved only if they are open.

```c
ESP_ERROR_CHECK(eh_agent_start());
eh_wifi_config_t nets[EH_WIFI_MAX];
int n = eh_wifi_list(nets, EH_WIFI_MAX);
for (int i = 0; i < n && i < EH_WIFI_MAX; i++) {
    my_wifi_remember(nets[i].ssid, nets[i].password); // the app's own storage
}
memset(nets, 0, sizeof(nets)); // the copies contain passwords
```

The Hub's `wifi_scan` needs SDK-managed Wi-Fi. `wifi_list`, `wifi_add` and `wifi_remove` work in both modes, and an app-managed station reads changes the next time it calls `eh_wifi_list()`.

### Migrating from 8.x

- Apps that only called `eh_agent_start()` relied on SDK-managed Wi-Fi: add `eh_manage_wifi()` after it. Without it the device has no network, so it cannot reach the Hub for remote OTA.
- `eh_agent_start_with_config()`, `eh_config_t` and `manage_network` are gone. `.manage_network = false` is now the default.
- `eh_wifi_set_managed()` is gone. Apps that took over the radio for their own provisioning now own Wi-Fi from the start and read `eh_wifi_list()`.
- `eh_wifi_join()` and `eh_wifi_join_state()` moved to `eh_agent_ext.h` for the bootloader's BLE provisioning. Use `eh_wifi_add()` to save a network.

Supported ESP-IDF: 5.4 and later. On ESP-IDF 6, cJSON and MQTT come from the component registry, and the app must enable `CONFIG_MBEDTLS_X509_CREATE_C` and `CONFIG_MBEDTLS_X509_CSR_WRITE_C` because mbedTLS 4 leaves the CSR writer off.

## Use it in a project

The repository root is the component. ESP-IDF names a component after its directory, so check it out as `eh_agent`, then `REQUIRES eh_agent`. Pin a release tag (`v<EH_SDK_VERSION>`).

With CMake, before `project()` in the top-level `CMakeLists.txt`:

```cmake
include(FetchContent)
FetchContent_Populate(eh_agent
    GIT_REPOSITORY https://github.com/esphub-ai/esphub-sdk.git
    GIT_TAG v9.0.0
    SOURCE_DIR ${CMAKE_BINARY_DIR}/eh_agent)
list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_BINARY_DIR}/eh_agent)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
```

With the ESP-IDF component manager, in `main/idf_component.yml`:

```yaml
dependencies:
  eh_agent:
    git: https://github.com/esphub-ai/esphub-sdk.git
    version: v9.0.0
```

## Versions

`EH_SDK_VERSION` in `include/eh_agent.h` is the version devices report to the Hub. Bump it in the change that alters the SDK: patch for fixes, minor for compatible additions or removals of unused API, major for breaking API changes. After merge, tag the commit `v<version>`. CI checks that the tag matches.

## Tests

- `npm test` compiles SDK sources on the host against small ESP-IDF stand-ins. It needs Node.js 24, a C compiler, `pkg-config` and the cJSON development package.
- `tests/fixtures/agent-qemu/run.py` builds a probe app with ESP-IDF 5.4.1 and runs it in QEMU until the UART reports PASS. CI runs it on esp32s3, and also builds the probe with ESP-IDF 6.1.1.
