/* Edit these five lines. The ESP8266 only supports 2.4 GHz WiFi. */
#ifndef MQTT_CONFIG_H
#define MQTT_CONFIG_H

#ifndef WIFI_SSID
#define WIFI_SSID  "Sai"
#endif
#ifndef WIFI_PASS
#define WIFI_PASS  "123456789"
#endif
#ifndef MQTT_HOST
#define MQTT_HOST  "10.232.210.124"      /* your laptop's IP: run  hostname -I  */
#endif
#ifndef MQTT_PORT
#define MQTT_PORT  1883
#endif
#ifndef DEVICE_ID
#define DEVICE_ID  "mini1"             /* topics become raayan/<DEVICE_ID>/... */
#endif

#endif
