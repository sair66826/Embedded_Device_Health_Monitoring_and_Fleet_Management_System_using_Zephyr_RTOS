# Raayan device health over MQTT (on-board ESP8266, stock AT firmware)

STM32: system_manager --mqtt_msgq--> mqtt thread (event, else health every 10 s)
  --USART6 (PC6/PC7) AT commands--> on-board ESP-07 (ESP8266) --WiFi--> Mosquitto on laptop
The ESP8266 is NOT reprogrammed. The STM32 sends AT commands (join WiFi, open TCP to the
broker) and builds the MQTT packets itself.

## 1. Laptop (Ubuntu)
    sudo apt install mosquitto mosquitto-clients
    sudo cp laptop/mosquitto.conf /etc/mosquitto/conf.d/raayan.conf
    sudo systemctl restart mosquitto
    hostname -I                  # first address = MQTT_HOST
    mosquitto_sub -h localhost -t 'raayan/#' -F '%I  %t  %p'     # leave running
If the board can't reach it:  sudo ufw allow 1883/tcp
Laptop and board must be on the same 2.4 GHz WiFi network (the ESP8266 has no 5 GHz).

## 2. STM32
Edit src/mqtt_config.h: WIFI_SSID, WIFI_PASS, MQTT_HOST (laptop IP), keep MQTT_PORT 1883.
Copy src/, prj.conf, CMakeLists.txt, app.overlay into the project.
Move the TFT CS wire from PB12 (buzzer) to PC4 (J4 pin 4).
    west build -p always
    west flash
Open the console (USART1). You will see, in order:
    ESP: connecting...
    ESP: joining WiFi "..."...
    ESP: WiFi ok
    ESP: MQTT connected to 192.168.x.x:1883
and the laptop terminal shows  raayan/mini1/status online, then health every 10 s.

## If it does not work (the console tells you which step)
 "no answer to AT"     module not responding. The ESP-07 AT firmware baud is usually 115200
                       (set in app.overlay, &usart6 current-speed). If your module is at 9600,
                       change that number to 9600.
 "WiFi join failed"    wrong name/password, or the network is 5 GHz only.
 "cannot open TCP"     wrong laptop IP, broker not running, or firewall (ufw allow 1883/tcp).
 "did not accept"      broker refused the connection (check mosquitto.conf is installed).

## Topics
    raayan/mini1/event    on every state change (not retained)
    raayan/mini1/health   every 10 s (retained)
    raayan/mini1/status   online / offline (retained; "offline" is the broker's last-will)
