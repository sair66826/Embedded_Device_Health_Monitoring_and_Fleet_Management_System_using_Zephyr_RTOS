#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/rtc.h>
#include <zephyr/logging/log.h>
#include "display.h"
#include "esp_link.h"

#define STACK_SIZE               2048
#define SENSOR_PRIORITY          2
#define SYSTEM_MANAGER_PRIORITY  2
#define LOGGER_PRIORITY          4
#define DISPLAY_PRIORITY         5
#define MQTT_PRIORITY            5

/* Debug switches: set to 0 to leave a part out while hunting a problem */
#define ENABLE_DISPLAY  1
#define ENABLE_MQTT     1
#define HEALTH_PERIOD_S          10

LOG_MODULE_REGISTER(device_logger, LOG_LEVEL_INF);

typedef enum { DEVICE_HEALTHY, DEVICE_WARNING, DEVICE_CRITICAL, DEVICE_FAULT } device_state_t;

typedef struct {
	float temperature;
	device_state_t state;
	bool sensor_ok;
	struct rtc_time timestamp;
} device_status_t;

typedef enum { EVENT_STATE_CHANGED, EVENT_SENSOR_FAILURE } event_type_t;

typedef struct {
	event_type_t type;
	device_state_t previous_state;
	device_state_t current_state;
	float temperature;
	struct rtc_time timestamp;
} event_t;

typedef struct {
	struct rtc_time timestamp;
	float temperature;
	bool sensor_ok;
} sensor_data_t;

static device_status_t device_status;
static device_state_t previous_state = DEVICE_HEALTHY;
K_MUTEX_DEFINE(device_status_mutex);

K_MSGQ_DEFINE(sensor_msgq, sizeof(sensor_data_t), 10, 4);
K_MSGQ_DEFINE(logger_msgq, sizeof(event_t), 10, 4);
K_MSGQ_DEFINE(mqtt_msgq, sizeof(event_t), 10, 4);   /* system manager -> mqtt thread */

/* Raayan board: external LM35 on PA1 (ADC1_IN1), defined in app.overlay */
/* Buzzer is on PB12 (active HIGH through a transistor). Force it OFF as early as possible. */
static const struct gpio_dt_spec buzzer = GPIO_DT_SPEC_GET(DT_NODELABEL(buzzer), gpios);

static int buzzer_off(void)
{
	if (gpio_is_ready_dt(&buzzer)) {
		gpio_pin_configure_dt(&buzzer, GPIO_OUTPUT_INACTIVE);
	}
	return 0;
}
SYS_INIT(buzzer_off, POST_KERNEL, 99);

static const struct device *const temp_dev = DEVICE_DT_GET(DT_NODELABEL(lm35));
static const struct device *const rtc = DEVICE_DT_GET(DT_NODELABEL(rtc));

static int read_temperature(float *temperature)
{
	struct sensor_value value;
	int ret = sensor_sample_fetch(temp_dev);

	if (ret < 0) {
		printk("sample_fetch failed: %d\n", ret);
		return ret;
	}
	/* LM35 is an external sensor -> AMBIENT_TEMP (DIE_TEMP is the STM32's internal one) */
	ret = sensor_channel_get(temp_dev, SENSOR_CHAN_AMBIENT_TEMP, &value);
	if (ret < 0) {
		printk("channel_get failed: %d\n", ret);
		return ret;
	}
	*temperature = (float)sensor_value_to_double(&value);
	return 0;
}

static const char *state_to_string(device_state_t s)
{
	switch (s) {
	case DEVICE_HEALTHY:  return "Healthy";
	case DEVICE_WARNING:  return "Warning";
	case DEVICE_CRITICAL: return "Critical";
	case DEVICE_FAULT:    return "Fault";
	default:              return "Unknown";
	}
}

static uint16_t state_to_color(device_state_t s)
{
	switch (s) {
	case DEVICE_HEALTHY:  return UI_GREEN;
	case DEVICE_WARNING:  return UI_YELLOW;
	case DEVICE_CRITICAL: return UI_ORANGE;
	default:              return UI_RED;
	}
}

static void sensor_thread(void *a, void *b, void *c)
{
	sensor_data_t d = {0};

	if (!device_is_ready(rtc)) {
		printk("RTC not ready\n");
		return;
	}
	if (!device_is_ready(temp_dev)) {
		printk("Temperature sensor not ready\n");
		return;
	}
	while (1) {
		d.sensor_ok = (read_temperature(&d.temperature) == 0);
		if (!d.sensor_ok) {
			d.temperature = 0;
		}
		if (rtc_get_time(rtc, &d.timestamp) != 0) {
			printk("RTC Read Failed\n");
		}
		if (k_msgq_put(&sensor_msgq, &d, K_NO_WAIT) != 0) {
			printk("Sensor Queue Full\n");
		}
		k_sleep(K_SECONDS(1));
	}
}

static void system_manager_thread(void *a, void *b, void *c)
{
	sensor_data_t d;
	event_t ev;

	while (1) {
		k_msgq_get(&sensor_msgq, &d, K_FOREVER);

		device_state_t st;

		if (!d.sensor_ok)              st = DEVICE_FAULT;
		else if (d.temperature > 55)   st = DEVICE_CRITICAL;
		else if (d.temperature > 45)   st = DEVICE_WARNING;
		else                           st = DEVICE_HEALTHY;

		k_mutex_lock(&device_status_mutex, K_FOREVER);
		device_status.temperature = d.temperature;
		device_status.sensor_ok = d.sensor_ok;
		device_status.timestamp = d.timestamp;
		device_status.state = st;
		k_mutex_unlock(&device_status_mutex);

		if (st != previous_state) {
			ev.type = EVENT_STATE_CHANGED;
			ev.previous_state = previous_state;
			ev.current_state = st;
			ev.temperature = d.temperature;
			ev.timestamp = d.timestamp;
			previous_state = st;
			k_msgq_put(&logger_msgq, &ev, K_NO_WAIT);
			k_msgq_put(&mqtt_msgq, &ev, K_NO_WAIT);
		}

		printk("Temp: %d.%02d C  State: %s  Time: %02d:%02d:%02d\n",
		       (int)d.temperature, (int)(d.temperature * 100) % 100 * (d.temperature < 0 ? -1 : 1),
		       state_to_string(st), d.timestamp.tm_hour, d.timestamp.tm_min, d.timestamp.tm_sec);
	}
}

static void logger_thread(void *a, void *b, void *c)
{
	event_t ev;

	while (1) {
		k_msgq_get(&logger_msgq, &ev, K_FOREVER);
		if (ev.type == EVENT_STATE_CHANGED) {
			LOG_INF("State: %s -> %s (%.2f C) at %04d-%02d-%02d %02d:%02d:%02d",
				state_to_string(ev.previous_state), state_to_string(ev.current_state),
				(double)ev.temperature,
				ev.timestamp.tm_year + 1900, ev.timestamp.tm_mon + 1, ev.timestamp.tm_mday,
				ev.timestamp.tm_hour, ev.timestamp.tm_min, ev.timestamp.tm_sec);
		} else {
			LOG_ERR("Sensor Failure");
		}
	}
}

static void display_thread(void *a, void *b, void *c)
{
	device_status_t s;

	if (ui_init() != 0) {
		printk("Display not ready\n");
		return;
	}
	while (1) {
		k_mutex_lock(&device_status_mutex, K_FOREVER);
		s = device_status;
		k_mutex_unlock(&device_status_mutex);

		ui_show_status(s.temperature, s.sensor_ok, state_to_string(s.state),
			       state_to_color(s.state), &s.timestamp);
		k_sleep(K_SECONDS(1));
	}
}

/*
 * MQTT thread: blocks on mqtt_msgq.
 *  - event arrives            -> publish it immediately
 *  - nothing for 10 seconds   -> publish the device health instead
 */
static void mqtt_thread(void *a, void *b, void *c)
{
	event_t ev;
	device_status_t s;

	esp_link_start();   /* join WiFi + connect to broker; events queue up meanwhile */

	while (1) {
		if (k_msgq_get(&mqtt_msgq, &ev, K_SECONDS(HEALTH_PERIOD_S)) == 0) {
			if (ev.type == EVENT_STATE_CHANGED) {
				esp_link_send_event(state_to_string(ev.previous_state),
						    state_to_string(ev.current_state), ev.temperature,
						    ev.current_state != DEVICE_FAULT, &ev.timestamp);
			}
		} else {
			/* timeout: no event for HEALTH_PERIOD_S -> send health */
			k_mutex_lock(&device_status_mutex, K_FOREVER);
			s = device_status;
			k_mutex_unlock(&device_status_mutex);

			esp_link_send_health(state_to_string(s.state), s.temperature, s.sensor_ok,
					     (uint32_t)(k_uptime_get() / 1000), &s.timestamp);
		}
	}
}

K_THREAD_STACK_DEFINE(sensor_stack, STACK_SIZE);
K_THREAD_STACK_DEFINE(system_manager_stack, STACK_SIZE);
K_THREAD_STACK_DEFINE(logger_stack, STACK_SIZE);
K_THREAD_STACK_DEFINE(display_stack, STACK_SIZE);
K_THREAD_STACK_DEFINE(mqtt_stack, STACK_SIZE);
static struct k_thread sensor_td, system_manager_td, logger_td, display_td, mqtt_td;

int main(void)
{
	/* Heartbeat: the green user LED (PB14) blinks once a second while the firmware runs.
	 * If it blinks but the console is silent, the problem is the serial connection/baud rate. */
	static const struct gpio_dt_spec hb = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);

	printk("\n== main() reached ==\n");
	if (gpio_is_ready_dt(&hb)) {
		gpio_pin_configure_dt(&hb, GPIO_OUTPUT_INACTIVE);
	}

	struct rtc_time set_tm = {
		.tm_year = 2026 - 1900, .tm_mon = 11, .tm_mday = 8,
		.tm_hour = 17, .tm_min = 17, .tm_sec = 0,
	};

	if (device_is_ready(rtc)) {
		rtc_set_time(rtc, &set_tm);
	}

	if (esp_link_init() != 0) {
		printk("ESP32 UART (usart6) not ready\n");
	}

	k_thread_create(&sensor_td, sensor_stack, K_THREAD_STACK_SIZEOF(sensor_stack),
			sensor_thread, NULL, NULL, NULL, SENSOR_PRIORITY, 0, K_NO_WAIT);
	k_thread_create(&system_manager_td, system_manager_stack, K_THREAD_STACK_SIZEOF(system_manager_stack),
			system_manager_thread, NULL, NULL, NULL, SYSTEM_MANAGER_PRIORITY, 0, K_NO_WAIT);
	k_thread_create(&logger_td, logger_stack, K_THREAD_STACK_SIZEOF(logger_stack),
			logger_thread, NULL, NULL, NULL, LOGGER_PRIORITY, 0, K_NO_WAIT);
#if ENABLE_DISPLAY
	k_thread_create(&display_td, display_stack, K_THREAD_STACK_SIZEOF(display_stack),
			display_thread, NULL, NULL, NULL, DISPLAY_PRIORITY, 0, K_NO_WAIT);
#endif
#if ENABLE_MQTT
	k_thread_create(&mqtt_td, mqtt_stack, K_THREAD_STACK_SIZEOF(mqtt_stack),
			mqtt_thread, NULL, NULL, NULL, MQTT_PRIORITY, 0, K_NO_WAIT);
#endif

	while (1) {                                   /* heartbeat */
		if (gpio_is_ready_dt(&hb)) {
			gpio_pin_toggle_dt(&hb);
		}
		k_sleep(K_MSEC(500));
	}
	return 0;
}
