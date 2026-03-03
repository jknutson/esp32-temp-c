/*
 * MIT License
 *
 * Copyright (c) 2017 David Antliff
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "esp_wifi.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "protocol_examples_common.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

#include "lwip/sockets.h"
#include "lwip/dns.h"
#include "lwip/netdb.h"

#include "esp_system.h"
#include "esp_log.h"
#include "mqtt_client.h"
#include "driver/gpio.h"

#include "onewire_bus.h"
#include "ds18b20.h"

#define ONEWIRE_BUS_GPIO		0
#define ONEWIRE_MAX_DS18B20 2

#define GPIO_DS18B20_0       (CONFIG_ONE_WIRE_GPIO)
#define MAX_DEVICES          (8)
#define DS18B20_RESOLUTION   (DS18B20_RESOLUTION_12_BIT)
#define SAMPLE_PERIOD        (30000)   // milliseconds

char *TAG = "ESP-DS18B20-C";
// TODO: revisit all uses of TAG, replace some with OneWireTAG
// TODO: revisit all calls to ESP_LOGI, evaluate log level for errors especially
char *MQ_TOPIC_BASE = "iot/esp32";

void app_main()
{
	// make some some important stuff is setup
	ESP_ERROR_CHECK(nvs_flash_init());
	ESP_ERROR_CHECK(esp_netif_init());
	ESP_ERROR_CHECK(esp_event_loop_create_default());
	// this could be improved, see protocols/README.md in esp-idf/examples
	ESP_ERROR_CHECK(example_connect());

	// Override global log level
	esp_log_level_set("*", ESP_LOG_INFO);

	// To debug, use 'make menuconfig' to set default Log level to DEBUG, then uncomment:
	//esp_log_level_set("owb", ESP_LOG_DEBUG);
	//esp_log_level_set("ds18b20", ESP_LOG_DEBUG);

	// get MAC addr to use as "unique" identifier
	uint8_t mac_i[6] = {0};
	esp_read_mac(mac_i, ESP_MAC_WIFI_STA);
	ESP_LOGI(TAG, "%02X%02X%02X%02X%02X%02X", mac_i[0], mac_i[1], mac_i[2], mac_i[3], mac_i[4], mac_i[5]);
	char s_mac[13];  // 12 chars + 1 for nul
	sprintf(s_mac, "%02X%02X%02X%02X%02X%02X", mac_i[0], mac_i[1], mac_i[2], mac_i[3], mac_i[4], mac_i[5]);


	// Stable readings require a brief period before communication
	vTaskDelay(2000.0 / portTICK_PERIOD_MS);

	// LEGACY ONEWIREBUS SYNTAX?
	// // Create a 1-Wire bus, using the RMT timeslot driver
	// OneWireBus * owb;
	// owb_rmt_driver_info rmt_driver_info;
	// owb = owb_rmt_initialize(&rmt_driver_info, GPIO_DS18B20_0, RMT_CHANNEL_1, RMT_CHANNEL_0);
	// owb_use_crc(owb, true);  // enable CRC check for ROM code

	// // Find all connected devices
	// ESP_LOGI(TAG, "Find devices");
	// OneWireBus_ROMCode device_rom_codes[MAX_DEVICES] = {0};
	// int num_devices = 0;
	// OneWireBus_SearchState search_state = {0};
	// bool found = false;
	// owb_search_first(owb, &search_state, &found);

	// MQTT
	esp_mqtt_client_config_t mqtt_cfg = {
		.broker.address.uri = CONFIG_BROKER_URL,
	};
	// LEGACY MQTT CONFIG
	// esp_mqtt_client_config_t mqtt_cfg = {
	// 	.uri = CONFIG_BROKER_URL,
	// };
	esp_mqtt_client_handle_t client = esp_mqtt_client_init(&mqtt_cfg);
	esp_mqtt_client_start(client);

	// 1-wire code sourced from espressif documentation example:
	// https://components.espressif.com/components/espressif/ds18b20/versions/0.2.0/readme
	// install 1-wire bus
	onewire_bus_handle_t bus = NULL;
	onewire_bus_config_t bus_config = {
		.bus_gpio_num = ONEWIRE_BUS_GPIO,
		.flags = {
			.en_pull_up = true, // enable the internal pull-up resistor in case the external device didn't have one
		}
	};
	onewire_bus_rmt_config_t rmt_config = {
		.max_rx_bytes = 10, // 1byte ROM command + 8byte ROM number + 1byte device command
	};
	ESP_ERROR_CHECK(onewire_new_bus_rmt(&bus_config, &rmt_config, &bus));

	int ds18b20_device_num = 0;
	ds18b20_device_handle_t ds18b20s[ONEWIRE_MAX_DS18B20];
	onewire_device_iter_handle_t iter = NULL;
	onewire_device_t next_onewire_device;
	esp_err_t search_result = ESP_OK;

	// create 1-wire device iterator, which is used for device search
	ESP_ERROR_CHECK(onewire_new_device_iter(bus, &iter));
	ESP_LOGI(TAG, "Device iterator created, start searching...");
	bool onewire_device_found = false;
	do {
		search_result = onewire_device_iter_get_next(iter, &next_onewire_device);
		if (search_result == ESP_OK) { // found a new device, let's check if we can upgrade it to a DS18B20
			ds18b20_config_t ds_cfg = {};
			onewire_device_address_t address;
			// check if the device is a DS18B20, if so, return the ds18b20 handle
			if (ds18b20_new_device_from_enumeration(&next_onewire_device, &ds_cfg, &ds18b20s[ds18b20_device_num]) == ESP_OK) {
				ds18b20_get_device_address(ds18b20s[ds18b20_device_num], &address);
				ESP_LOGI(TAG, "Found a DS18B20[%d], address: %016llX", ds18b20_device_num, address);
				onewire_device_found = true;
				ds18b20_device_num++;
			} else {
				ESP_LOGI(TAG, "Found an unknown device, address: %016llX", next_onewire_device.address);
			}
		}
	} while (search_result != ESP_ERR_NOT_FOUND);
	ESP_ERROR_CHECK(onewire_del_device_iter(iter));
	ESP_LOGI(TAG, "Searching done, %d DS18B20 device(s) found", ds18b20_device_num);

	// Now you have the DS18B20 sensor handle, you can use it to read the temperature

	// LEGACY ONEWIRE CODE
	// while (found)
	// {
	// 	char rom_code_s[17];
	// 	owb_string_from_rom_code(search_state.rom_code, rom_code_s, sizeof(rom_code_s));
	// 	ESP_LOGI(TAG, "  %d : %s", num_devices, rom_code_s);
	// 	device_rom_codes[num_devices] = search_state.rom_code;
	// 	++num_devices;
	// 	owb_search_next(owb, &search_state, &found);
	// }
	// ESP_LOGI(TAG, "Found %d device%s", num_devices, num_devices == 1 ? "" : "s");

	// // In this example, if a single device is present, then the ROM code is probably
	// // not very interesting, so just print it out. If there are multiple devices,
	// // then it may be useful to check that a specific device is present.

	// if (num_devices == 1)
	// {
	// 	// For a single device only:
	// 	OneWireBus_ROMCode rom_code;
	// 	owb_status status = owb_read_rom(owb, &rom_code);
	// 	if (status == OWB_STATUS_OK)
	// 	{
	// 		char rom_code_s[OWB_ROM_CODE_STRING_LENGTH];
	// 		owb_string_from_rom_code(rom_code, rom_code_s, sizeof(rom_code_s));
	// 		ESP_LOGI(TAG, "Single device %s present", rom_code_s);
	// 	}
	// 	else
	// 	{
	// 		ESP_LOGI(TAG, "An error occurred reading ROM code: %d", status);
	// 	}
	// }
	// else
	// {
	// 	// Search for a known ROM code (LSB first):
	// 	// For example: 0x1502162ca5b2ee28
	// 	OneWireBus_ROMCode known_device = {
	// 		.fields.family = { 0x28 },
	// 		.fields.serial_number = { 0xee, 0xb2, 0xa5, 0x2c, 0x16, 0x02 },
	// 		.fields.crc = { 0x15 },
	// 	};
	// 	char rom_code_s[OWB_ROM_CODE_STRING_LENGTH];
	// 	owb_string_from_rom_code(known_device, rom_code_s, sizeof(rom_code_s));
	// 	bool is_present = false;

	// 	owb_status search_status = owb_verify_rom(owb, known_device, &is_present);
	// 	if (search_status == OWB_STATUS_OK)
	// 	{
	// 		ESP_LOGI(TAG, "Device %s is %s", rom_code_s, is_present ? "present" : "not present");
	// 	}
	// 	else
	// 	{
	// 		ESP_LOGI(TAG, "An error occurred searching for known device: %d", search_status);
	// 	}
	// }

	// LEGACY ONEWIRE CODE
	// // Create DS18B20 devices on the 1-Wire bus
	// DS18B20_Info * devices[MAX_DEVICES] = {0};
	// for (int i = 0; i < num_devices; ++i)
	// {
	// 	DS18B20_Info * ds18b20_info = ds18b20_malloc();  // heap allocation
	// 	devices[i] = ds18b20_info;

	// 	if (num_devices == 1)
	// 	{
	// 		ESP_LOGI(TAG, "Single device optimisations enabled");
	// 		ds18b20_init_solo(ds18b20_info, owb);          // only one device on bus
	// 	}
	// 	else
	// 	{
	// 		ds18b20_init(ds18b20_info, owb, device_rom_codes[i]); // associate with bus and device
	// 	}
	// 	ds18b20_use_crc(ds18b20_info, true);           // enable CRC check on all reads
	// 	ds18b20_set_resolution(ds18b20_info, DS18B20_RESOLUTION);
	// }

	// // Check for parasitic-powered devices
	// bool parasitic_power = false;
	// ds18b20_check_for_parasite_power(owb, &parasitic_power);
	// if (parasitic_power) {
	// 	ESP_LOGI(TAG, "Parasitic-powered devices detected");
	// }

	// // In parasitic-power mode, devices cannot indicate when conversions are complete,
	// // so waiting for a temperature conversion must be done by waiting a prescribed duration
	// owb_use_parasitic_power(owb, parasitic_power);

#ifdef CONFIG_ENABLE_STRONG_PULLUP_GPIO
	// LEGACY ONEWIRE CODE
	// An external pull-up circuit is used to supply extra current to OneWireBus devices
	// during temperature conversions.
	// owb_use_strong_pullup_gpio(owb, CONFIG_STRONG_PULLUP_GPIO);
#endif

	// main loop
	for (;;) {
		// first lop to read from onewire device(s)
		float readings[ONEWIRE_MAX_DS18B20] = { 0 };
		ESP_ERROR_CHECK(ds18b20_trigger_temperature_conversion_for_all(bus));
		for (int i = 0; i < ds18b20_device_num; i ++) {
			ESP_ERROR_CHECK(ds18b20_get_temperature(ds18b20s[i], &readings[i]));
			ESP_LOGI(TAG, "temperature read from DS18B20[%d]: %.2fC", i, readings[i]);
		}

		// second loop to do something with readings
		for (int i = 0; i < ds18b20_device_num; i ++) {
			// convert temp(c) to temp(f) and publish via mqtt
			float temp_f = (readings[i] * 9 / 5) + 32;
			char s_temp_f[8];  // TODO: figure out what size this should be
			sprintf(s_temp_f, "%.2f", temp_f);
			char mq_topic_temp_f[128]; // TODO: figure out size of this char array
			sprintf(mq_topic_temp_f, "%s-%s-%i/temperature_f", MQ_TOPIC_BASE, s_mac, i);
			// publish MQTT message(s)
			int temp_f_msg_id = esp_mqtt_client_publish(client, mq_topic_temp_f, s_temp_f, 0, 0, 0);
			ESP_LOGI(TAG, "MQTT published - topic:%s, payload:%s, id:%i", mq_topic_temp_f, s_temp_f, temp_f_msg_id);
		}
	}
	// LEGACY ONEWIRE CODE
	// // Read temperatures more efficiently by starting conversions on all devices at the same time
	// int errors_count[MAX_DEVICES] = {0};
	// if (num_devices > 0) {
	// 	TickType_t last_wake_time = xTaskGetTickCount();

	// 	// main loop
	// 	for (;;) {
	// 		ds18b20_convert_all(owb);

	// 		// In this application all devices use the same resolution,
	// 		// so use the first device to determine the delay
	// 		ds18b20_wait_for_conversion(devices[0]);

	// 		// Read the results immediately after conversion otherwise it may fail
	// 		// (using printf before reading may take too long)
	// 		float readings[MAX_DEVICES] = { 0 };
	// 		DS18B20_ERROR errors[MAX_DEVICES] = { 0 };

	// 		for (int i = 0; i < num_devices; ++i) {
	// 			errors[i] = ds18b20_read_temp(devices[i], &readings[i]);
	// 		}

	// 		// Print results in a separate loop, after all have been read
	// 		for (int i = 0; i < num_devices; ++i) {
	// 			if (errors[i] != DS18B20_OK) {
	// 				++errors_count[i];
	// 			}

	// 			// ESP_LOGI(TAG, "  %d: %.1f    %d errors", i, readings[i], errors_count[i]);
	// 			float temp_f = (readings[i] * 9 / 5) + 32;
	// 			char s_temp_f[8];  // TODO: figure out what size this should be
	// 			sprintf(s_temp_f, "%.2f", temp_f);
	// 			char mq_topic_temp_f[128]; // TODO: figure out size of this char array
	// 			sprintf(mq_topic_temp_f, "%s-%s-%i/temperature_f", MQ_TOPIC_BASE, s_mac, i);
	// 			// publish MQTT message(s)
	// 			int temp_f_msg_id = esp_mqtt_client_publish(client, mq_topic_temp_f, s_temp_f, 0, 0, 0);
	// 			ESP_LOGI(TAG, "MQTT published - topic:%s, payload:%s, id:%i", mq_topic_temp_f, s_temp_f, temp_f_msg_id);
	// 		}

	// 		vTaskDelayUntil(&last_wake_time, SAMPLE_PERIOD / portTICK_PERIOD_MS);
	// 	}
	// }
	// else
	// {
	// 	ESP_LOGI(TAG, "No DS18B20 devices detected!");
	// }

	// // clean up dynamically allocated data
	// for (int i = 0; i < num_devices; ++i)
	// {
	// 	ds18b20_free(&devices[i]);
	// }
	// owb_uninitialize(owb);

	ESP_LOGI(TAG, "Restarting now.");
	fflush(stdout);
	vTaskDelay(1000 / portTICK_PERIOD_MS);
	esp_restart();
}
