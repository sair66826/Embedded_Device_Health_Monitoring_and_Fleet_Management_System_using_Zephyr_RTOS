/*
 * MQTT over the on-board ESP8266 (stock AT firmware) on USART6 (PC6 TX / PC7 RX).
 * The STM32 sends AT commands to join WiFi and open a TCP connection to the broker,
 * and builds the MQTT packets itself. Nothing on the ESP8266 needs reprogramming.
 */
#ifndef ESP_LINK_H
#define ESP_LINK_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/drivers/rtc.h>

int esp_link_init(void);     /* set up the UART receive interrupt */
void esp_link_start(void);   /* join WiFi + connect to the broker (blocks; call from mqtt thread) */

/* state change -> raayan/<id>/event */
void esp_link_send_event(const char *prev_state, const char *new_state,
			 float temp_c, bool sensor_ok, const struct rtc_time *t);

/* periodic report -> raayan/<id>/health (retained) */
void esp_link_send_health(const char *state, float temp_c, bool sensor_ok,
			  uint32_t uptime_s, const struct rtc_time *t);

#endif
