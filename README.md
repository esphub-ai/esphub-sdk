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

## Device State

Starting with v9.7.0, an app can save **one private snapshot per device**. An owner can read the last upload even while the board is in deep sleep. The app chooses the format and keeps any history it needs inside that snapshot. A write replaces the entire previous value. The limit is **1 MiB (1,048,576 bytes)**, including any application headers.

Call from an application task after `eh_agent_start()` once the network and [TLS clock](docs/porting.md#time) are ready. These are blocking HTTPS calls using the provisioned Hub and device token. They work independently of the MQTT session. Existing apps need no changes. The SDK starts no timer or background transfer for State.

```c
#include "eh_agent.h"

esp_err_t save_before_sleep(void)
{
    static const char snapshot[] =
        "{\"battery_pct\":82,\"soil_pct\":31,\"watering_utc\":[\"2026-12-29T22:00:00Z\"]}";
    return eh_state_write(snapshot, sizeof(snapshot) - 1);
}
```

- `eh_state_read(buffer, capacity, &size)` reads raw bytes. On success, use exactly `size` bytes. Add your own terminator for strings. If the buffer is too small, the call returns `ESP_ERR_INVALID_SIZE` with the required size and leaves the buffer untouched. Use `eh_state_read(NULL, 0, &size)` to check the size.
- `ESP_ERR_NOT_FOUND` on read means the device has never written a snapshot on a State-capable Hub. `eh_state_write(NULL, 0)` saves an empty one. Reading it returns `ESP_OK` with size zero.
- `eh_state_write_stream(size, source, ctx)` pulls exactly `size` bytes. Fill every requested chunk or return an error. `eh_state_read_stream(sink, ctx)` pushes each chunk to the sink. Both use a 512-byte transfer buffer in addition to the usual HTTP/TLS resources. The [example](examples/device_state.c) shows small JSON snapshots and streaming from and to a file.
- Wait for `ESP_OK` before sleeping or committing a downloaded file. An interrupted upload of fewer than the declared bytes keeps the old snapshot. If the response is lost after all bytes were sent, read back to check which snapshot was saved. Keep uploads small on battery power.

An owner can call EspHub MCP `state_read` with `device_id` and `devices:read`. It returns size, UTC upload time and small text directly, with bounded base64 pages for larger or binary data. Application timestamps describe when a reading was taken. The upload time describes when the Hub received it. [Protocol and pagination](https://github.com/esphub-ai/esphub#device-state).

## Wi-Fi

The saved networks (up to `EH_WIFI_MAX`, most recently used first) are shared with the EspHub Bootloader. USB setup, the bootloader's setup hotspot and the Hub's `wifi_add` tool write them.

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

### Bootloader setup hotspot

When the EspHub Bootloader has no saved network, or has had no Hub session for a minute, it opens an open access point named `EspHub-` plus the last four hex digits of its AP MAC address. Its station keeps trying the saved networks, except while a client that has made a request in the last two minutes is connected, because an attempt on another channel would drop that client. The hotspot closes once the Hub session has been up for 30 seconds and no client has made a request for 30 seconds. Once the page shows "Online", it offers "Restart into the app" if an app is installed.

A client joins the hotspot and sends the same JSON operations as the USB console to `POST http://192.168.4.1/api`:

| Request | Reply |
|---|---|
| `{"op":"wifi.scan"}` | `{"ssids":[...]}`, strongest first |
| `{"op":"wifi.join","ssid":"...","password":"..."}` | `{"joining":true}`; use `""` for an open network and add `"hidden":true` for a hidden one |
| `{"op":"wifi.status"}` | `{"state":"joining"\|"saved"\|"failed"\|"idle","connected":"<ssid>","hub":<bool>,"app":<bool>}`; `app` means an app is installed |
| `{"op":"app.start"}` | `{"restarting":true}`, then the device restarts into the installed app; `{"error":"no bootable app"}` otherwise |

`GET /` serves a page that does the same, and every DNS name resolves to the hotspot, so phones open it as a captive portal. Joining a network on another channel moves the hotspot to that channel, so a client can drop briefly and must rejoin before it reads `wifi.status`. A network is saved only after the device gets an IP address on it.

### Transmit power

The SDK caps Wi-Fi transmit power at 8.5 dBm by default (`CONFIG_EH_WIFI_TX_POWER_DEFAULT`, 34 in 0.25 dBm steps). It applies the cap before the first scan or association whenever it starts the station or changes the radio mode, in the EspHub Bootloader and in SDK-managed apps. At the ESP-IDF default of 20 dBm, boards with a weak 3.3 V supply, such as the M5Stack Chain DualKey, reset while they associate or download an update. Apps that manage Wi-Fi themselves call `eh_wifi_apply_tx_power()` after `esp_wifi_start()`.

Change the cap per device with the Hub's `wifi_tx_power` tool or the console command `wifi tx_power [<dBm> | default]`. Without an argument the command prints the current state. The value is saved in NVS `eh/txq` and is shared with the bootloader. ESP-IDF rounds the value down to a step supported by the chip and driver, so the command prints the value the driver reports.

- **Changes during a Hub session are trials.** The new value takes effect at once. It is saved only if the Hub session is still up 60 seconds later and Wi-Fi has not disconnected in between. Otherwise the previous value returns, and a restart within those 60 seconds restores it at boot. A value that breaks the connection therefore cannot strand a remote device.
- **Changes without a Hub session are saved at once.** This is the USB console case.
- **Reporting.** Hello and `status` report `tx_power`:
  - `qdbm`: the driver's value, or null while Wi-Fi is off.
  - `saved`: the saved value, or null for the default.
  - `default`.
  - `trial` or `rolled_back`, when present.
  
  Each trial ends with a `wifi.tx_power` event `{"qdbm":<value>,"kept":<bool>}`.

The Hub's `wifi_scan` needs SDK-managed Wi-Fi. `wifi_list`, `wifi_add` and `wifi_remove` work in both modes, and an app-managed station reads changes the next time it calls `eh_wifi_list()`.

### Upgrading to 9.2

The EspHub Bootloader and SDK-managed apps transmit at 8.5 dBm instead of the ESP-IDF default of 20 dBm. Devices far from their access point may need a higher cap. Set it per device as described in [Transmit power](#transmit-power), or for a whole build with `CONFIG_EH_WIFI_TX_POWER_DEFAULT`.

### Migrating from 8.x

- Apps that only called `eh_agent_start()` relied on SDK-managed Wi-Fi: add `eh_manage_wifi()` after it. Without it the device has no network, so it cannot reach the Hub for remote OTA.
- `eh_agent_start_with_config()`, `eh_config_t` and `manage_network` are gone. `.manage_network = false` is now the default.
- `eh_wifi_set_managed()` is gone. Apps that took over the radio for their own provisioning now own Wi-Fi from the start and read `eh_wifi_list()`.
- `eh_wifi_join()` and `eh_wifi_join_state()` moved to `eh_agent_ext.h` for the bootloader's Wi-Fi setup. Use `eh_wifi_add()` to save a network.

Supported ESP-IDF: 5.4 and later. On ESP-IDF 6, cJSON and MQTT come from the component registry, and the app must enable `CONFIG_MBEDTLS_X509_CREATE_C` and `CONFIG_MBEDTLS_X509_CSR_WRITE_C` because mbedTLS 4 leaves the CSR writer off.

## Use it in a project

The repository root is the component. ESP-IDF names a component after its directory, so check it out as `eh_agent`, then `REQUIRES eh_agent`. Pin a release tag (`v<EH_SDK_VERSION>`).

With CMake, before `project()` in the top-level `CMakeLists.txt`:

```cmake
include(FetchContent)
FetchContent_Populate(eh_agent
    GIT_REPOSITORY https://github.com/esphub-ai/esphub-sdk.git
    GIT_TAG v9.7.0
    SOURCE_DIR ${CMAKE_BINARY_DIR}/eh_agent)
list(APPEND EXTRA_COMPONENT_DIRS ${CMAKE_BINARY_DIR}/eh_agent)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
```

With the ESP-IDF component manager, in `main/idf_component.yml`:

```yaml
dependencies:
  eh_agent:
    git: https://github.com/esphub-ai/esphub-sdk.git
    version: v9.7.0
```

## Versions

`EH_SDK_VERSION` in `include/eh_agent.h` is the version devices report to the Hub. Bump it in the change that alters the SDK: patch for fixes, minor for compatible additions or removals of unused API, major for breaking API changes. After merge, tag the commit `v<version>`. CI checks that the tag matches.

## Tests

- `npm test` compiles SDK sources on the host against small ESP-IDF stand-ins. It needs Node.js 24, a C compiler, `pkg-config` and the cJSON development package.
- `tests/fixtures/agent-qemu/run.py` builds a probe app with ESP-IDF 5.4.1 and runs it in QEMU until the UART reports PASS. CI runs it on esp32s3, and also builds the probe with ESP-IDF 6.1.1.
