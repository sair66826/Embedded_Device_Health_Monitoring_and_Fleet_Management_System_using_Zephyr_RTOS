#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/ring_buffer.h>
#include <string.h>
#include <stdio.h>
#include "esp_link.h"
#include "mqtt_config.h"

static const struct device *const esp_uart = DEVICE_DT_GET(DT_ALIAS(esp_uart));

/* ------------------------------------------------------------------ UART RX */
RING_BUF_DECLARE(rx_rb, 512);

static void uart_isr(const struct device *dev, void *user)
{
	uint8_t b[32];

	while (uart_irq_update(dev) && uart_irq_is_pending(dev)) {
		if (uart_irq_rx_ready(dev)) {
			int n = uart_fifo_read(dev, b, sizeof(b));

			if (n > 0) {
				ring_buf_put(&rx_rb, b, n);
			}
		}
	}
}

int esp_link_init(void)
{
	if (!device_is_ready(esp_uart)) {
		return -ENODEV;
	}
	uart_irq_callback_user_data_set(esp_uart, uart_isr, NULL);
	uart_irq_rx_enable(esp_uart);
	return 0;
}

/* ----------------------------------------------------------- AT command layer */
static char resp[512];          /* everything received since the last command */
static size_t resp_len;

static void resp_clear(void)
{
	uint8_t b;

	while (ring_buf_get(&rx_rb, &b, 1) == 1) { }
	resp_len = 0;
}

static void pump(void)
{
	uint8_t b;

	while (ring_buf_get(&rx_rb, &b, 1) == 1) {
		if (resp_len >= sizeof(resp)) {              /* keep the newest half */
			memmove(resp, resp + sizeof(resp) / 2, sizeof(resp) / 2);
			resp_len = sizeof(resp) / 2;
		}
		resp[resp_len++] = (char)b;
	}
}

/* index of needle in resp (binary safe), or -1 */
static int find(const char *needle, size_t from)
{
	size_t n = strlen(needle);

	for (size_t i = from; i + n <= resp_len; i++) {
		if (memcmp(resp + i, needle, n) == 0) {
			return (int)i;
		}
	}
	return -1;
}

/* 1 = "ok" text seen, -1 = "bad" text seen, 0 = timeout */
static int wait_for(const char *ok, const char *bad, int timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	do {
		pump();
		if (ok && find(ok, 0) >= 0) {
			return 1;
		}
		if (bad && find(bad, 0) >= 0) {
			return -1;
		}
		k_msleep(5);
	} while (k_uptime_get() < end);
	return 0;
}

static void tx_bytes(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		uart_poll_out(esp_uart, p[i]);
	}
}

static int at_cmd(const char *cmd, const char *ok, const char *bad, int timeout_ms)
{
	resp_clear();
	tx_bytes((const uint8_t *)cmd, strlen(cmd));
	tx_bytes((const uint8_t *)"\r\n", 2);
	return wait_for(ok, bad, timeout_ms);
}

/* Print what the module last said (printable characters only, line breaks as '|'). */
static void dump_resp(void)
{
	pump();
	printk("ESP: module said: ");
	for (size_t i = 0; i < resp_len; i++) {
		char c = resp[i];

		if (c == '\r') {
			continue;
		}
		printk("%c", c == '\n' ? '|' : (c >= 32 && c < 127 ? c : '.'));
	}
	printk("\n");
}

/* AT strings need " , \ escaped with a backslash */
static void at_escape(char *out, size_t n, const char *in)
{
	size_t o = 0;

	for (; *in && o + 2 < n; in++) {
		if (*in == '"' || *in == ',' || *in == '\\') {
			out[o++] = '\\';
		}
		out[o++] = *in;
	}
	out[o] = '\0';
}

/* Send raw bytes over the open TCP connection. */
static bool tcp_send(const uint8_t *data, size_t len)
{
	char cmd[24];

	snprintk(cmd, sizeof(cmd), "AT+CIPSEND=%u", (unsigned)len);
	if (at_cmd(cmd, ">", "ERROR", 3000) != 1) {
		return false;
	}
	resp_clear();
	tx_bytes(data, len);
	return wait_for("SEND OK", "ERROR", 5000) == 1;
}

/* ------------------------------------------------------------ MQTT 3.1.1 packets */
static size_t put_str(uint8_t *p, const char *s)
{
	size_t n = strlen(s);

	p[0] = n >> 8;
	p[1] = n & 0xFF;
	memcpy(p + 2, s, n);
	return n + 2;
}

static size_t put_remaining_length(uint8_t *p, size_t len)
{
	size_t i = 0;

	do {
		uint8_t d = len % 128;

		len /= 128;
		p[i++] = len ? (d | 0x80) : d;
	} while (len);
	return i;
}

static uint8_t pkt[320];

static size_t build_connect(const char *client_id, const char *will_topic, const char *will_msg)
{
	uint8_t body[200];
	size_t n = 0;

	n += put_str(body + n, "MQTT");
	body[n++] = 4;          /* protocol level 3.1.1 */
	body[n++] = 0x26;       /* clean session + will flag + will retain, will QoS 0 */
	body[n++] = 0;          /* keep-alive 30 s */
	body[n++] = 30;
	n += put_str(body + n, client_id);
	n += put_str(body + n, will_topic);
	n += put_str(body + n, will_msg);

	size_t h = 0;

	pkt[h++] = 0x10;
	h += put_remaining_length(pkt + h, n);
	memcpy(pkt + h, body, n);
	return h + n;
}

static size_t build_publish(const char *topic, const char *payload, bool retain)
{
	size_t tl = strlen(topic), pl = strlen(payload);
	size_t rem = 2 + tl + pl;
	size_t h = 0;

	if (rem + 4 > sizeof(pkt)) {
		return 0;
	}
	pkt[h++] = 0x30 | (retain ? 1 : 0);
	h += put_remaining_length(pkt + h, rem);
	h += put_str(pkt + h, topic);
	memcpy(pkt + h, payload, pl);
	return h + pl;
}

/* ----------------------------------------------------------------- connection */
static bool link_up;

static bool mqtt_publish_raw(const char *topic, const char *payload, bool retain)
{
	size_t n = build_publish(topic, payload, retain);

	return n && tcp_send(pkt, n);
}

static bool link_connect(void)
{
	char cmd[160], ssid[48], pass[80], topic[48];
	bool alive = false;

	link_up = false;
	printk("ESP: connecting...\n");


	for (int i = 0; i < 3 && !alive; i++) {
		alive = at_cmd("AT", "OK", "ERROR", 1000) == 1;
		if (!alive) {
			k_msleep(300);
		}
	}
	if (!alive) {
		printk("ESP: no answer to AT on USART6 (module off? wrong baud in overlay?)\n");
		return false;
	}
	at_cmd("ATE0", "OK", NULL, 1000);
	at_cmd("AT+CWMODE=1", "OK", "ERROR", 2000);

	/* already on WiFi? (old firmware: +CWJAP:"ssid"   no AP: "No AP") */
	at_cmd("AT+CWJAP?", "OK", "ERROR", 3000);
	if (find("+CWJAP:", 0) < 0) {
		at_escape(ssid, sizeof(ssid), WIFI_SSID);
		at_escape(pass, sizeof(pass), WIFI_PASS);
		snprintk(cmd, sizeof(cmd), "AT+CWJAP=\"%s\",\"%s\"", ssid, pass);
		printk("ESP: joining WiFi \"%s\"...\n", WIFI_SSID);
		if (at_cmd(cmd, "OK", "FAIL", 25000) != 1) {
			int p = find("+CWJAP:", 0);

			printk("ESP: WiFi join failed\n");
			if (p >= 0 && (size_t)p + 7 < resp_len) {
				printk("ESP: error code %c  (1 = timeout, 2 = WRONG PASSWORD, "
				       "3 = network \"%s\" NOT FOUND, 4 = connect failed)\n",
				       resp[p + 7], WIFI_SSID);
			}
			dump_resp();
			return false;
		}
	}
	printk("ESP: WiFi ok\n");

	at_cmd("AT+CIPMUX=0", "OK", "ERROR", 2000);
	at_cmd("AT+CIPCLOSE", "OK", "ERROR", 1500);     /* ignore result: may not be open */
	snprintk(cmd, sizeof(cmd), "AT+CIPSTART=\"TCP\",\"%s\",%d", MQTT_HOST, MQTT_PORT);
	if (at_cmd(cmd, "OK", "ERROR", 10000) != 1) {
		printk("ESP: cannot open TCP to %s:%d (broker running? firewall? wrong IP?)\n",
		       MQTT_HOST, MQTT_PORT);
		dump_resp();
		return false;
	}

	snprintk(topic, sizeof(topic), "raayan/%s/status", DEVICE_ID);
	size_t n = build_connect("raayan-" DEVICE_ID, topic, "offline");

	if (!tcp_send(pkt, n)) {
		printk("ESP: MQTT CONNECT send failed\n");
		return false;
	}
	/* CONNACK arrives as  +IPD,4:<20 02 00 00> */
	int idx = -1;

	for (int i = 0; i < 300 && idx < 0; i++) {          /* up to ~3 s */
		pump();
		int p = find("+IPD,", 0);
		int colon = p >= 0 ? find(":", p) : -1;

		if (colon >= 0 && (size_t)colon + 4 < resp_len + 0) {
			idx = colon + 1;
		}
		if (idx < 0) {
			k_msleep(10);
		}
	}
	if (idx < 0 || (uint8_t)resp[idx] != 0x20 || (uint8_t)resp[idx + 3] != 0x00) {
		printk("ESP: broker did not accept MQTT CONNECT\n");
		dump_resp();
		return false;
	}

	link_up = true;
	mqtt_publish_raw(topic, "online", true);
	printk("ESP: MQTT connected to %s:%d\n", MQTT_HOST, MQTT_PORT);
	return true;

}

void esp_link_start(void)
{
	link_connect();
}

/* Publish; if the link dropped, reconnect once and retry so the message is not lost. */
static void publish(const char *kind, const char *payload, bool retain)
{
	char topic[48];

	snprintk(topic, sizeof(topic), "raayan/%s/%s", DEVICE_ID, kind);

	if (!link_up && !link_connect()) {
		printk("ESP: not connected, dropped %s\n", kind);
		return;
	}
	if (mqtt_publish_raw(topic, payload, retain)) {
		return;
	}
	link_up = false;
	if (link_connect() && mqtt_publish_raw(topic, payload, retain)) {
		return;
	}
	link_up = false;
	printk("ESP: publish failed, dropped %s\n", kind);
}

/* ------------------------------------------------------------------ messages */
static void fmt_temp(char *out, size_t n, float t)
{
	int tenths = (int)(t * 10 + (t < 0 ? -0.5f : 0.5f));
	int a = tenths < 0 ? -tenths : tenths;

	snprintk(out, n, "%s%d.%d", tenths < 0 ? "-" : "", a / 10, a % 10);
}

static void fmt_ts(char *out, size_t n, const struct rtc_time *t)
{
	snprintk(out, n, "%04d-%02d-%02dT%02d:%02d:%02d", t->tm_year + 1900, t->tm_mon + 1,
		 t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec);
}

void esp_link_send_event(const char *prev_state, const char *new_state,
			 float temp_c, bool sensor_ok, const struct rtc_time *t)
{
	char temp[16], ts[40], line[192];

	fmt_temp(temp, sizeof(temp), temp_c);
	fmt_ts(ts, sizeof(ts), t);
	snprintk(line, sizeof(line),
		 "{\"type\":\"event\",\"prev\":\"%s\",\"state\":\"%s\",\"temp\":%s,"
		 "\"sensor_ok\":%s,\"ts\":\"%s\"}",
		 prev_state, new_state, sensor_ok ? temp : "null",
		 sensor_ok ? "true" : "false", ts);
	publish("event", line, false);
}

void esp_link_send_health(const char *state, float temp_c, bool sensor_ok,
			  uint32_t uptime_s, const struct rtc_time *t)
{
	char temp[16], ts[40], line[192];

	fmt_temp(temp, sizeof(temp), temp_c);
	fmt_ts(ts, sizeof(ts), t);
	snprintk(line, sizeof(line),
		 "{\"type\":\"health\",\"state\":\"%s\",\"temp\":%s,\"sensor_ok\":%s,"
		 "\"uptime_s\":%u,\"ts\":\"%s\"}",
		 state, sensor_ok ? temp : "null", sensor_ok ? "true" : "false",
		 (unsigned)uptime_s, ts);
	publish("health", line, true);
}
