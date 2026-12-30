if(IDF_VERSION_MAJOR GREATER_EQUAL 6)
    set(json_component espressif__cjson)
    set(mqtt_component espressif__mqtt)
else()
    set(json_component json)
    set(mqtt_component mqtt)
endif()

if(CONFIG_EH_SOFTAP_WIFI)
    set(softap_source "src/eh_softap.c")
endif()
if(NOT CONFIG_EH_LAUNCHER)
    set(tunnel_source "src/eh_tunnel.c")
endif()
idf_component_register(
    SRCS ${softap_source} ${tunnel_source} "src/eh_agent.c" "src/eh_state.c" "src/eh_console.c" "src/eh_hub.c" "src/eh_iot.c" "src/eh_registry.c" "src/eh_net.c" "src/eh_wifi.c" "src/eh_tx_power.c" "src/eh_wifi_setup.c" "src/eh_util.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES esp_partition esp_http_client ${json_component} esp_event
    PRIV_REQUIRES esp_http_server lwip ${mqtt_component} app_update nvs_flash esp_netif esp_wifi esp_eth esp_timer esp-tls mbedtls
                  esp_app_format esp_system log heap)
