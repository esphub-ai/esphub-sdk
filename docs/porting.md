# Porting firmware to the EspHub SDK

This guide is for people and coding agents who add EspHub to existing ESP-IDF firmware. Follow it in order: decide the call order, choose one Wi-Fi mode, then check the rules for NVS, OTA and time.

## What `eh_agent_start()` does

It runs once and returns after these steps. Everything except the default event loop is safe to repeat in the firmware.

| Step | Effect on the firmware |
|---|---|
| `nvs_flash_init()` on the default partition, never erasing | The firmware's own `nvs_flash_init()` then returns `ESP_OK` |
| `esp_netif_init()` | Idempotent: a second call returns `ESP_OK` |
| `esp_event_loop_create_default()` | A second call returns `ESP_ERR_INVALID_STATE`. See [Call order](#call-order) |
| Registers `IP_EVENT` handlers for station, Ethernet and PPP, and a `WIFI_EVENT` handler | Listening only. The firmware's own handlers still receive every event |
| Loads the saved networks from NVS `eh/wifis` | No driver calls |
| Registers the built-in commands `help`, `version`, `heap` and `wifi` | Uses 4 of `CONFIG_EH_MAX_CMDS` slots |
| Starts the `eh_agent` task (`CONFIG_EH_TASK_STACK`, priority `CONFIG_EH_TASK_PRIO`) | Connects to the Hub once any uplink has an IP address |

It never initializes or connects the Wi-Fi driver, starts BLE, starts SNTP or brings up Ethernet. Only `eh_manage_wifi()` touches the Wi-Fi driver.

## Call order

- Call `eh_agent_start()` once, from `app_main()` or an application task, not from an event handler.
- ESP-IDF has a single default event loop. `esp_event_loop_create_default()` returns `ESP_ERR_INVALID_STATE` when the loop already exists, and the SDK needs the loop to register its handlers. Find every place the firmware and its components create the loop:
  - If they tolerate `ESP_ERR_INVALID_STATE` (`if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)`), call `eh_agent_start()` first. This is the usual wrapper:

    ```c
    void upstream_main(void); // the firmware's app_main, renamed at build time

    void app_main(void)
    {
        ESP_ERROR_CHECK(eh_agent_start());
        upstream_main();
    }
    ```

  - If they use `ESP_ERROR_CHECK(esp_event_loop_create_default())`, the firmware aborts when the SDK started first. Either call `eh_agent_start()` after that line, or patch the line to tolerate `ESP_ERR_INVALID_STATE`.
- `eh_manage_wifi()` and the `eh_wifi_*` functions need `eh_agent_start()` to have run.

## Choose one Wi-Fi mode

Decide once per firmware. There is no runtime handoff between the SDK and the firmware.

| The firmware | Mode | What to do |
|---|---|---|
| Has no Wi-Fi code, or its Wi-Fi code only joins a network | SDK-managed | Call `eh_manage_wifi()` after `eh_agent_start()` and remove or skip the firmware's own Wi-Fi start-up |
| Owns Wi-Fi: its own connection manager, provisioning portal, SoftAP, ESP-NOW, mesh or a local web server over AP | App-managed | Do not call `eh_manage_wifi()`. Feed `eh_wifi_list()` into the firmware's credential store |
| Uses only Ethernet or PPP | Neither | Bring the uplink up as usual. The agent connects once it has an IP address |

### SDK-managed

`eh_manage_wifi()` initializes the driver, creates the default station netif and connects to the saved networks: visible ones strongest first, then the rest, with backoff.

- The firmware must not call `esp_wifi_init()`, `esp_netif_create_default_wifi_sta()`, `esp_wifi_start()`, `esp_wifi_set_config()` or `esp_wifi_connect()`. A second default station netif asserts.
- Use the IP address the SDK obtains. Read the connected network with `esp_wifi_sta_get_ap_info()`.
- Change saved networks with `eh_wifi_add()` and `eh_wifi_remove()`. They only edit the saved list:
  - While offline, the SDK retries at once, including a network just added.
  - While connected, it keeps the current network and uses a new one on its next connection cycle, after a disconnect or reboot.
  - Removing the network it is connected to makes it disconnect and try the others.
  - There is no public "join now" call and no join progress. An on-device Wi-Fi screen saves the network and then watches `esp_wifi_sta_get_ap_info()` or `eh_connected()`.
- `eh_manage_wifi()` returns `ESP_ERR_INVALID_STATE` if the firmware already initialized Wi-Fi.

### App-managed

The firmware keeps its Wi-Fi code. EspHub only shares credentials with it.

1. After `eh_agent_start()` and before the firmware first connects, copy the saved networks into the firmware's own store:

   ```c
   eh_wifi_config_t nets[EH_WIFI_MAX];
   int n = eh_wifi_list(nets, EH_WIFI_MAX); // most recently used first
   for (int i = 0; i < n && i < EH_WIFI_MAX; i++) {
       firmware_add_network(nets[i].ssid, nets[i].password); // the firmware's own API
   }
   memset(nets, 0, sizeof(nets)); // the copies contain passwords
   ```

2. Do nothing when the user joins another network inside the firmware. When the firmware's station obtains an IP address, the agent reads the network with `esp_wifi_get_config()` and saves it to `eh/wifis` if it is new or its password changed. The EspHub Bootloader uses these networks for OTA. Networks without a passphrase are saved only if they are open, so Enterprise and OWE networks are not learned.
3. Optionally call `eh_wifi_add()` or `eh_wifi_remove()` when the firmware's own UI saves or forgets a network.

The Hub's `wifi_scan` needs SDK-managed Wi-Fi. `wifi_list`, `wifi_add` and `wifi_remove` change `eh/wifis`, and the firmware sees those changes the next time it reads `eh_wifi_list()`, usually at boot.

## NVS

The NVS partition is shared. Namespace `eh` holds the Hub host, the device token and the saved networks.

- Do not erase NVS on `ESP_ERR_NVS_NO_FREE_PAGES` or `ESP_ERR_NVS_NEW_VERSION_FOUND`. By the time the firmware runs, `eh_agent_start()` has already initialized NVS, so patch the upstream recovery to a plain `nvs_flash_init()`.
- `nvs_flash_erase()`, for example in a factory reset, removes the EspHub registration and the saved networks. The device then needs USB setup again.

## OTA

EspHub installs apps from the EspHub Bootloader. Disable the firmware's own OTA so it cannot write to the bootloader's slots. For a remote update, the Hub reboots the device into the bootloader with `bootloader_enter`.

## Time

The SDK does not start SNTP in apps. If `CONFIG_MBEDTLS_HAVE_TIME_DATE=y`, the Hub's certificate cannot be verified until the firmware sets the system time, and the SDK logs a hint.

## Checklist

1. List every `esp_event_loop_create_default()` call in the firmware and its components, and fix the call order or tolerate `ESP_ERR_INVALID_STATE`.
2. Choose one Wi-Fi mode from the table and follow its section.
3. SDK-managed: confirm that nothing else initializes, configures or connects Wi-Fi.
4. App-managed: confirm that the firmware reads `eh_wifi_list()` before its first connection.
5. Remove NVS erasing on init errors.
6. Disable the firmware's own OTA.
7. Set `sdk.version` to the SDK tag you build against.
