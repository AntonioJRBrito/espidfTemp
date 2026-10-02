idf_component_register(
    SRCS
        "main.cpp"
        "event_bus.cpp"
        # "net_manager.cpp"
        # "sync_manager.cpp"
        "storage_manager.cpp"
        # "socket_manager.cpp"
        # "web_manager.cpp"
        # "hue_manager.cpp"
        # "mqtt_manager.cpp"
        # "ota_manager.cpp"
        # "device_manager.cpp"
        #
       
    INCLUDE_DIRS
        "."
        "../components/dns_server/include"
        "../components/qrcode"
        
    REQUIRES
        esp_common
        nvs_flash
        esp_wifi
        esp_http_server
        esp_https_server
        esp_eth
        cjson
        driver
        esp_http_client
        app_update
        esp_partition

    EMBED_TXTFILES
        "../data/index.html"
        "../data/configurar.html"
        "../data/atualizar.html"
        "../data/css/igra.css"
        "../data/css/bootstrap.min.css"
        "../data/js/messages.js"
        "../data/ha/description.xml"
        "../data/ha/device.json"
        "../data/ha/devices.json"
        "../data/ha/msearch"
        "../data/ha/notify"
        "../data/js/icons.js"
        "../data/js/messages.js"

    EMBED_FILES
        "../data/img/logomarca.png"
        "../data/img/favicon.ico"
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -std=gnu++20
    -Wno-return-type
    -Wno-missing-field-initializers
    -Wno-unused-function
)