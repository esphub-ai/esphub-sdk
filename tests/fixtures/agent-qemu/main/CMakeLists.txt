idf_component_register(SRCS "probe.c" INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "../../../../src"
    REQUIRES eh_agent nvs_flash esp_timer heap)
idf_component_get_property(eh_lib eh_agent COMPONENT_LIB)
target_compile_options(${eh_lib} PRIVATE -fstack-usage -Wstack-usage=2048)
foreach(symbol xQueueSemaphoreTake eh_net_start eh_net_has_ip
        eh_iot_start eh_iot_stop eh_iot_events eh_iot_publish eh_iot_control)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${symbol}")
endforeach()
