/*
 * wifi_app.c
 *
 *  Created on: Oct 17, 2021
 *      Author: kjagu
 */

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "lwip/netdb.h"
#include "nvs.h"
#include "app_nvs.h"
#include "http_server.h"
#include "rgb_led.h"
#include "tasks_common.h"
#include "wifi_app.h"

// Tag used for ESP serial console messages
static const char TAG [] = "wifi_app";

// Used for returning the WiFi configuration
wifi_config_t *wifi_config = NULL;

// Used to track the number for retries when a connection attempt fails
static int g_retry_number = 0;

static bool g_clear_button = false;
/**
 * Wifi application event group handle and status bits
 */
static EventGroupHandle_t wifi_app_event_group;
const int WIFI_APP_CONNECTING_USING_SAVED_CREDS_BIT			= BIT0;
const int WIFI_APP_CONNECTING_FROM_HTTP_SERVER_BIT			= BIT1;
const int WIFI_APP_USER_REQUESTED_STA_DISCONNECT_BIT		= BIT2;
const int WIFI_APP_STA_CONNECTED_GOT_IP_BIT					= BIT3;

// Queue handle used to manipulate the main queue of events
static QueueHandle_t wifi_app_queue_handle;

// netif objects for the station and access point
esp_netif_t* esp_netif_sta = NULL;
esp_netif_t* esp_netif_ap  = NULL;

extern EventGroupHandle_t led_event_group;
extern const int RGB_LED_BIT;

// One-shot timer used to hide the AP a few seconds after a portal-initiated connect succeeds
static esp_timer_handle_t ap_disable_timer = NULL;

/**
 * Timer callback: posts a message so the AP is disabled from the wifi_app task context.
 */
static void ap_disable_timer_cb(void *arg)
{
	wifi_app_send_message(WIFI_APP_MSG_AP_AUTO_DISABLE);
}

/**
 * Enables or disables the SoftAP by switching the WiFi mode.
 * @param active true  -> WIFI_MODE_APSTA (AP advertised alongside the station)
 *               false -> WIFI_MODE_STA   (AP hidden, station only)
 * @note Retries to work around the race where esp_wifi_set_mode() can return
 *       ESP_ERR_WIFI_STOP_STATE while the driver is mid state-change.
 */
static void wifi_app_set_ap_active(bool active)
{
	wifi_mode_t mode = active ? WIFI_MODE_APSTA : WIFI_MODE_STA;
	int retries = MAX_CONNECTION_RETRIES;
	while (ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(mode)) != ESP_OK && --retries)
	{
		ESP_LOGE(TAG, "Failed to set wifi mode");
		taskYIELD();
	}
	if (!retries)
		ESP_ERROR_CHECK(esp_wifi_set_mode(mode));
}

/**
 * WiFi application event handler
 * @param arg data, aside from event data, that is passed to the handler when it is called
 * @param event_base the base id of the event to register the handler for
 * @param event_id the id fo the event to register the handler for
 * @param event_data event data
 */
static void wifi_app_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
	if (event_base == WIFI_EVENT)
	{
		switch (event_id)
		{
			case WIFI_EVENT_AP_START:
				ESP_LOGI(TAG, "WIFI_EVENT_AP_START");
				break;

			case WIFI_EVENT_AP_STOP:
				ESP_LOGI(TAG, "WIFI_EVENT_AP_STOP");
				break;

			case WIFI_EVENT_AP_STACONNECTED: //when AP connected
				roomsense_iq_shared.wifi_app_shared.g_ap_connection_status = true;
				ESP_LOGI(TAG, " --------------> WIFI_EVENT_AP_STACONNECTED");
				break;

			case WIFI_EVENT_AP_STADISCONNECTED: // AP disconnect
				roomsense_iq_shared.wifi_app_shared.g_ap_connection_status = false;
				ESP_LOGI(TAG, "---------------> WIFI_EVENT_AP_STADISCONNECTED esp_wifi_deauth_sta");
				break;

			case WIFI_EVENT_STA_START:
				ESP_LOGI(TAG, "WIFI_EVENT_STA_START");
				break;

			case WIFI_EVENT_STA_CONNECTED:{ // station connects
					ESP_LOGI(TAG, "WIFI_EVENT_STA_CONNECTED");
					nvs_handle handle;
					esp_err_t esp_err;
					char static_ip[32] = {0};
					char ipType[8] = {0};

					ESP_LOGI(TAG, "app_nvs_load_sta_creds: Loading Network config settings from flash");

					if (nvs_open("net_config", NVS_READONLY, &handle) == ESP_OK)
					{
						size_t len = 32;
						nvs_get_blob(handle, "staticIpValue", static_ip, &len);
						len=16;
						nvs_get_blob(handle, "ipType", ipType, &len);

						nvs_close(handle);

						printf("app_nvs_load_sta_creds: staticIpValue: %s ipType: %s\n", static_ip, ipType);
					}
					else
					{
						return;
					}
					if(!strncmp(ipType,"static",6)){
						if (esp_netif_dhcpc_stop(arg) != ESP_OK) {
							ESP_LOGE(TAG, "Failed to stop dhcp client");
							return;
						}
						esp_netif_ip_info_t ip;
						memset(&ip, 0 , sizeof(esp_netif_ip_info_t));
						ip.ip.addr = ipaddr_addr(static_ip);
						ip.netmask.addr = ipaddr_addr("255.255.255.0");
						ip.gw.addr = ipaddr_addr("192.168.1.1");
						if (esp_netif_set_ip_info(arg, &ip) != ESP_OK) {
							ESP_LOGE(TAG, "Failed to set ip info");
							return;
						}
						ESP_LOGD(TAG, "Success to set static ip");
					}
					break;
				}

			case WIFI_EVENT_STA_DISCONNECTED: //station disconnect
				ESP_LOGI(TAG, "WIFI_EVENT_STA_DISCONNECTED");
				const wifi_event_sta_disconnected_t *wifi_event_sta_disconnected = (const wifi_event_sta_disconnected_t *)event_data;
				ESP_LOGE(TAG, "WIFI_EVENT_STA_DISCONNECTED, reason code %d, retries %d", wifi_event_sta_disconnected->reason, g_retry_number);

				EventBits_t eventBits = xEventGroupGetBits(wifi_app_event_group);

				// if user requested disconnect, bring the AP back up for reconfiguration and don't retry
				if (eventBits & WIFI_APP_USER_REQUESTED_STA_DISCONNECT_BIT) {
					ESP_LOGI(TAG, "User requested disconnect, not retrying");
					wifi_app_set_ap_active(true);
					wifi_app_send_message(WIFI_APP_MSG_STA_DISCONNECTED);
				} else {
					g_retry_number++;

					if (eventBits & WIFI_APP_CONNECTING_FROM_HTTP_SERVER_BIT) {
						// Portal-initiated attempt: the user is connected via the AP, so keep it up.
						if (g_retry_number >= MAX_CONNECTION_RETRIES) {
							ESP_LOGE(TAG, "Max retries reached, not retrying");
							wifi_app_set_ap_active(true); // ensure AP stays up to report the failure
							wifi_app_send_message(WIFI_APP_MSG_STA_DISCONNECTED);
						} else {
							esp_wifi_connect();
						}
					} else {
						// Saved-cred / normal reconnect: keep retrying silently in STA-only mode;
						// only re-advertise the AP once we've failed enough times.
						if (g_retry_number >= AP_FALLBACK_RETRIES) {
							ESP_LOGI(TAG, "Reconnect failed %d times, re-enabling AP", g_retry_number);
							wifi_app_set_ap_active(true);
						}
						esp_wifi_connect(); // keep trying forever
					}
				}

				break;
		}
	}
	else if (event_base == IP_EVENT)
	{
		switch (event_id)
		{
			case IP_EVENT_STA_GOT_IP: // Station connected and got IP
				ESP_LOGI(TAG, "IP_EVENT_STA_GOT_IP");
				wifi_app_send_message(WIFI_APP_MSG_STA_CONNECTED_GOT_IP);
				break;
		}
	}
}

/**
 * Initializes the WiFi application event handler for WiFi and IP events.
 */
static void wifi_app_event_handler_init(void)
{
	// Event loop for the WiFi driver
	ESP_ERROR_CHECK(esp_event_loop_create_default());
	esp_netif_sta = esp_netif_create_default_wifi_sta();
	// Event handler for the connection
	ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_app_event_handler, esp_netif_sta));
	ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, &wifi_app_event_handler, esp_netif_sta));
}


/**
 * Initializes the TCP stack and default WiFi configuration.
 */
static void wifi_app_default_wifi_init(void)
{
	// Initialize the TCP stack
	ESP_ERROR_CHECK(esp_netif_init());

	// Default WiFi config - operations must be in this order!
	wifi_init_config_t wifi_init_config = WIFI_INIT_CONFIG_DEFAULT();
	ESP_ERROR_CHECK(esp_wifi_init(&wifi_init_config));
	ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
//	esp_netif_sta = esp_netif_create_default_wifi_sta();
	esp_netif_ap = esp_netif_create_default_wifi_ap();
}

/**
 * Configures the WiFi access point settings and assigns the static IP to the SoftAP.
 */
static void wifi_app_soft_ap_config(void)
{
	char ap_ssid[MAX_SSID_LENGTH + 1] = {0};

	// SoftAP - WiFi access point configuration
	wifi_config_t ap_config =
	{
		.ap = {
				.ssid = {0},
				.ssid_len = 0,
				.password = WIFI_AP_PASSWORD,
				.channel = WIFI_AP_CHANNEL,
				.ssid_hidden = WIFI_AP_SSID_HIDDEN,
				.authmode = WIFI_AUTH_WPA2_PSK,
				.max_connection = WIFI_AP_MAX_CONNECTIONS,
				.beacon_interval = WIFI_AP_BEACON_INTERVAL,
		},
	};

	// Configure DHCP for the AP
	esp_netif_ip_info_t ap_ip_info;
	memset(&ap_ip_info, 0x00, sizeof(ap_ip_info));

	strcpy((char *)&ap_ssid, WIFI_AP_SSID); // prefix

	//Add the sensor's location to the SSID
	if (roomsense_iq_shared.location[0] != '\0')
	{
		// location will be truncated so that ap_ssid <= 32 chars
		strncat((char *)&ap_ssid, roomsense_iq_shared.location, MAX_SSID_LENGTH - strlen(WIFI_AP_SSID) - 1 - 4);
		strcat((char *)&ap_ssid, "-");
	}

	//Add the last 4 digit of mac address to the SSID
	strcat((char *)&ap_ssid, roomsense_iq_shared.mac_address + strlen(roomsense_iq_shared.mac_address) - 4);
	memcpy((char *)ap_config.ap.ssid, (char *)&ap_ssid, MAX_SSID_LENGTH);
	ap_config.ap.ssid_len = strlen(ap_ssid);
	//set access point password
	memset(ap_config.ap.password, 0x00, sizeof(ap_config.ap.password));


	strcpy((char *)ap_config.ap.password, (char *)roomsense_iq_shared.ap_key);

	esp_netif_dhcps_stop(esp_netif_ap);					///> must call this first
	inet_pton(AF_INET, WIFI_AP_IP, &ap_ip_info.ip);		///> Assign access point's static IP, GW, and netmask
	inet_pton(AF_INET, WIFI_AP_GATEWAY, &ap_ip_info.gw);
	inet_pton(AF_INET, WIFI_AP_NETMASK, &ap_ip_info.netmask);
	ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_ip_info(esp_netif_ap, &ap_ip_info));			///> Statically configure the network interface
	ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_start(esp_netif_ap));						///> Start the AP DHCP server (for connecting stations e.g. your mobile device)

	ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_APSTA));						///> Setting the mode as Access Point / Station Mode
	ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_config(ESP_IF_WIFI_AP, &ap_config));			///> Set our configuration
	ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_AP_BANDWIDTH));		///> Our default bandwidth 20 MHz
	ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_STA_POWER_SAVE));						///> Power save set to "NONE"

}

/**
 * Connects the ESP32 to an external AP using the updated station configuration
 */
static void wifi_app_connect_sta(void)
{
	ESP_ERROR_CHECK(esp_wifi_set_config(ESP_IF_WIFI_STA, wifi_app_get_wifi_config()));
	ESP_ERROR_CHECK(esp_wifi_connect());
}

/**
 * Main task for the WiFi application
 * @param pvParameters parameter which can be passed to the task
 */
static void wifi_app_task(void *pvParameters)
{
	wifi_app_queue_message_t msg;
	EventBits_t eventBits;

	// Initialize the event handler
	wifi_app_event_handler_init();

	// Initialize the TCP/IP stack and WiFi config
	wifi_app_default_wifi_init();

	// SoftAP config
	wifi_app_soft_ap_config();

	// Start WiFi
	ESP_ERROR_CHECK(esp_wifi_start());

	// Send first event message
	wifi_app_send_message(WIFI_APP_MSG_LOAD_SAVED_CREDENTIALS);

	for (;;)
	{
		if (xQueueReceive(wifi_app_queue_handle, &msg, portMAX_DELAY))
		{
			switch (msg.msgID)
			{
				case WIFI_APP_MSG_LOAD_SAVED_CREDENTIALS:
					ESP_LOGI(TAG, "WIFI_APP_MSG_LOAD_SAVED_CREDENTIALS");

					if (app_nvs_load_sta_creds())
					{
						ESP_LOGI(TAG, "Loaded station configuration");
						wifi_app_set_ap_active(false); // hide the AP while attempting the saved-cred connect
						wifi_app_connect_sta();
						xEventGroupSetBits(wifi_app_event_group, WIFI_APP_CONNECTING_USING_SAVED_CREDS_BIT);
					}
					else
					{
						// No saved credentials: leave the AP up (APSTA) so the user can configure via the portal
						ESP_LOGI(TAG, "Unable to load station configuration");
					}

					// Next, start the web server
					wifi_app_send_message(WIFI_APP_MSG_START_HTTP_SERVER);

					break;

				case WIFI_APP_MSG_START_HTTP_SERVER:
					ESP_LOGI(TAG, "WIFI_APP_MSG_START_HTTP_SERVER");

					http_server_start();
					//rgb_led_http_server_started();

					break;

				case WIFI_APP_MSG_CONNECTING_FROM_HTTP_SERVER:
					ESP_LOGI(TAG, "WIFI_APP_MSG_CONNECTING_FROM_HTTP_SERVER");

					xEventGroupSetBits(wifi_app_event_group, WIFI_APP_CONNECTING_FROM_HTTP_SERVER_BIT);

					// Attempt a connection
					wifi_app_connect_sta();

					// Set current number of retries to zero
					g_retry_number = 0;

					roomsense_iq_shared.wifi_app_shared.g_wifi_connection_status = true;

					// Let the HTTP server know about the connection attempt
					http_server_monitor_send_message(HTTP_MSG_WIFI_CONNECT_INIT);

					break;

				case WIFI_APP_MSG_STA_CONNECTED_GOT_IP:
					ESP_LOGI(TAG, "WIFI_APP_MSG_STA_CONNECTED_GOT_IP");

					xEventGroupSetBits(wifi_app_event_group, WIFI_APP_STA_CONNECTED_GOT_IP_BIT);

					roomsense_iq_shared.wifi_app_shared.g_wifi_connection_status = true;
					http_server_monitor_send_message(HTTP_MSG_WIFI_CONNECT_SUCCESS);

					g_retry_number = 0; ///> Reset the failed-reconnect counter now that we are connected

					eventBits = xEventGroupGetBits(wifi_app_event_group);

					///> Capture how we connected before the bit is cleared below
					bool connected_from_http = (eventBits & WIFI_APP_CONNECTING_FROM_HTTP_SERVER_BIT);

					if (eventBits & WIFI_APP_CONNECTING_USING_SAVED_CREDS_BIT) ///> Save STA creds only if connecting from the http server (not loaded from NVS)
					{
						xEventGroupClearBits(wifi_app_event_group, WIFI_APP_CONNECTING_USING_SAVED_CREDS_BIT); ///> Clear the bits, in case we want to disconnect and reconnect, then start again
					}
					else
					{
						app_nvs_save_sta_creds();
					}

					if (connected_from_http)
					{
						xEventGroupClearBits(wifi_app_event_group, WIFI_APP_CONNECTING_FROM_HTTP_SERVER_BIT);
						///> Portal-initiated connect: keep the AP up briefly so the captive-portal UI
						///> can poll for success, then hide it after a short grace period.
						esp_timer_stop(ap_disable_timer); // no-op if not running; restart cleanly
						ESP_ERROR_CHECK(esp_timer_start_once(ap_disable_timer, (uint64_t)AP_DISABLE_DELAY_MS * 1000));
					}
					else
					{
						wifi_app_set_ap_active(false); ///> Normal connect: hide the AP now that WiFi is up
					}

					break;

				case WIFI_APP_MSG_USER_REQUESTED_STA_DISCONNECT:
					ESP_LOGI(TAG, "WIFI_APP_MSG_USER_REQUESTED_STA_DISCONNECT");
					roomsense_iq_shared.rgb_led_state = WIFI_DISCONNECTED;
					xEventGroupSetBits(led_event_group, RGB_LED_BIT);
					roomsense_iq_shared.wifi_app_shared.g_wifi_connection_status = false;

					eventBits = xEventGroupGetBits(wifi_app_event_group);

					if (eventBits & WIFI_APP_STA_CONNECTED_GOT_IP_BIT)
					{
						xEventGroupSetBits(wifi_app_event_group, WIFI_APP_USER_REQUESTED_STA_DISCONNECT_BIT);

						g_retry_number = 0;
						g_clear_button = true;
						ESP_ERROR_CHECK(esp_wifi_disconnect());
						app_nvs_clear_sta_creds();
						//app_nvs_clear_mqtt_creds();
						rgb_led_http_server_started(); ///> todo: rename this status LED to a name more meaningful (to your liking)...

					}

					break;

				case WIFI_APP_MSG_REQUEST_STA_DISCONNECT_SWITCH:

				break;

				case WIFI_APP_MSG_STA_DISCONNECTED:
					ESP_LOGI(TAG, "WIFI_APP_MSG_STA_DISCONNECTED");
					roomsense_iq_shared.wifi_app_shared.g_wifi_connection_status = false;

					eventBits = xEventGroupGetBits(wifi_app_event_group);
					if (eventBits & WIFI_APP_CONNECTING_USING_SAVED_CREDS_BIT)
					{
						ESP_LOGI(TAG, "WIFI_APP_MSG_STA_DISCONNECTED: ATTEMPT USING SAVED CREDENTIALS");
						xEventGroupClearBits(wifi_app_event_group, WIFI_APP_CONNECTING_USING_SAVED_CREDS_BIT);
					}
					else if (eventBits & WIFI_APP_CONNECTING_FROM_HTTP_SERVER_BIT)
					{
						ESP_LOGI(TAG, "WIFI_APP_MSG_STA_DISCONNECTED: ATTEMPT FROM THE HTTP SERVER");
						xEventGroupClearBits(wifi_app_event_group, WIFI_APP_CONNECTING_FROM_HTTP_SERVER_BIT);
						http_server_monitor_send_message(HTTP_MSG_WIFI_CONNECT_FAIL);
					}
					else if (eventBits & WIFI_APP_USER_REQUESTED_STA_DISCONNECT_BIT)
					{
						ESP_LOGI(TAG, "WIFI_APP_MSG_STA_DISCONNECTED: USER REQUESTED DISCONNECTION");
						xEventGroupClearBits(wifi_app_event_group, WIFI_APP_USER_REQUESTED_STA_DISCONNECT_BIT);
						http_server_monitor_send_message(HTTP_MSG_WIFI_USER_DISCONNECT);
					}
					else
					{
						ESP_LOGI(TAG, "WIFI_APP_MSG_STA_DISCONNECTED: ATTEMPT FAILED, CHECK WIFI ACCESS POINT AVAILABILITY");
						// Adjust this case to your needs - maybe you want to keep trying to connect...
					}

					if (eventBits & WIFI_APP_STA_CONNECTED_GOT_IP_BIT)
					{
						xEventGroupClearBits(wifi_app_event_group, WIFI_APP_STA_CONNECTED_GOT_IP_BIT);
					}

					break;

				case WIFI_APP_MSG_UPDATE_AP_KEY:
					    ESP_LOGI(TAG, "updating AP Key");
					    if( ESP_OK == app_nvs_save_ap_key())
					    {
					    	wifi_app_soft_ap_config(); // re-applies the AP config (and re-asserts APSTA)
					    	// If we are already connected, keep the AP hidden instead of popping it back up
					    	if (xEventGroupGetBits(wifi_app_event_group) & WIFI_APP_STA_CONNECTED_GOT_IP_BIT)
					    		wifi_app_set_ap_active(false);
					    	http_server_monitor_send_message(HTTP_MSG_AP_KEY_UPDATE_SUCCESS);
					    }
					    else
					    {
					    	http_server_monitor_send_message(HTTP_MSG_AP_KEY_UPDATE_FAIL);
					    }
					break;

				case WIFI_APP_MSG_UPDATE_AP_ENABLE:
					    ESP_LOGI(TAG, "AP Enable");
					    wifi_app_soft_ap_config();
					break;

				case WIFI_APP_MSG_AP_AUTO_DISABLE:
					ESP_LOGI(TAG, "WIFI_APP_MSG_AP_AUTO_DISABLE");
					// Grace period after a portal connect expired: hide the AP, but only if
					// we are still connected (a drop in the meantime manages the AP itself).
					if (xEventGroupGetBits(wifi_app_event_group) & WIFI_APP_STA_CONNECTED_GOT_IP_BIT)
					{
						wifi_app_set_ap_active(false);
					}
					break;

				default:
					break;

			}
		}
	}
}

BaseType_t wifi_app_send_message(wifi_app_message_e msgID)
{
	wifi_app_queue_message_t msg;
	msg.msgID = msgID;
	return xQueueSend(wifi_app_queue_handle, &msg, portMAX_DELAY);
}

wifi_config_t* wifi_app_get_wifi_config(void)
{
	return wifi_config;
}



void wifi_app_start(void)
{
	ESP_LOGI(TAG, "STARTING WIFI APPLICATION");

	// Start WiFi started LED
	//rgb_led_wifi_app_started();


	roomsense_iq_shared.rgb_led_state = WIFI_DISCONNECTED;
	xEventGroupSetBits(led_event_group, RGB_LED_BIT);

	// Disable default WiFi logging messages
	esp_log_level_set("wifi", ESP_LOG_NONE);

	// Allocate memory for the wifi configuration
	wifi_config = (wifi_config_t*)malloc(sizeof(wifi_config_t));
	memset(wifi_config, 0x00, sizeof(wifi_config_t));

	// Create message queue
	wifi_app_queue_handle = xQueueCreate(3, sizeof(wifi_app_queue_message_t));

	// Create Wifi application event group
	wifi_app_event_group = xEventGroupCreate();

	// Create the one-shot timer that hides the AP after a portal-initiated connect
	const esp_timer_create_args_t ap_disable_timer_args = {
		.callback = &ap_disable_timer_cb,
		.name     = "ap_disable"
	};
	ESP_ERROR_CHECK(esp_timer_create(&ap_disable_timer_args, &ap_disable_timer));

	// Start the WiFi application task
	xTaskCreatePinnedToCore(&wifi_app_task, "wifi_app_task", WIFI_APP_TASK_STACK_SIZE, NULL, WIFI_APP_TASK_PRIORITY, NULL, WIFI_APP_TASK_CORE_ID);
}









