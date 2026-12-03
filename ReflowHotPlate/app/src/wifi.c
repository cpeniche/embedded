/*
 * Wi-Fi station: connects to the networks stored with the shell, and logs the
 * web UI address once DHCP gives us one.
 *
 * Store a network once (kept in flash, survives reboots and reflashing):
 *   wifi cred add -s "<SSID>" -k 1 -p "<password>"     (-k 1 = WPA2-PSK)
 *   wifi cred auto_connect
 * Other commands: wifi cred list, wifi cred delete "<SSID>", wifi status.
 *
 * After a drop the ESP32 driver reconnects by itself (CONFIG_ESP32_WIFI_STA_RECONNECT);
 * this file only starts the first connection and retries it if it fails.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_credentials.h>

#include "wifi.h"

LOG_MODULE_REGISTER(wifi_conn, LOG_LEVEL_INF);

#define RETRY_DELAY K_SECONDS(30)

static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

static void connect_work_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(connect_work, connect_work_fn);

static void connect_work_fn(struct k_work *work)
{
	struct net_if *iface = net_if_get_wifi_sta();
	int ret;

	ARG_UNUSED(work);

	if (iface == NULL) {
		LOG_ERR("No Wi-Fi interface");
		return;
	}

	/* Already connected (by us or by the driver's own reconnect). */
	if (!net_if_is_dormant(iface)) {
		return;
	}

	if (wifi_credentials_is_empty()) {
		LOG_WRN("No Wi-Fi network stored. In the shell: "
			"wifi cred add -s \"<SSID>\" -k 1 -p \"<password>\", then: wifi cred auto_connect");
		return;
	}

	ret = net_mgmt(NET_REQUEST_WIFI_CONNECT_STORED, iface, NULL, 0);
	if (ret < 0) {
		LOG_WRN("Wi-Fi connect request failed (%d), retrying", ret);
		k_work_reschedule(&connect_work, RETRY_DELAY);
	}
}

static void wifi_event(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	const struct wifi_status *status = cb->info;

	ARG_UNUSED(iface);

	if (event == NET_EVENT_WIFI_CONNECT_RESULT) {
		if (status != NULL && status->status != 0) {
			LOG_WRN("Wi-Fi connection failed (%d), retrying in 30 s", status->status);
			k_work_reschedule(&connect_work, RETRY_DELAY);
		} else {
			LOG_INF("Wi-Fi connected, waiting for an address");
		}
	} else if (event == NET_EVENT_WIFI_DISCONNECT_RESULT) {
		LOG_WRN("Wi-Fi disconnected");
	}
}

static void ipv4_event(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	char addr[NET_IPV4_ADDR_LEN];
	struct in_addr *ip;

	ARG_UNUSED(cb);
	ARG_UNUSED(event);

	ip = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);
	if (ip != NULL && net_addr_ntop(AF_INET, ip, addr, sizeof(addr)) != NULL) {
		LOG_INF("Web UI: http://%s/  or  http://%s.local/", addr, CONFIG_NET_HOSTNAME);
	}
}

void wifi_init(void)
{
	net_mgmt_init_event_callback(&wifi_cb, wifi_event,
				     NET_EVENT_WIFI_CONNECT_RESULT |
					     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	net_mgmt_init_event_callback(&ipv4_cb, ipv4_event, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ipv4_cb);

	/* Give the Wi-Fi driver a moment to come up. */
	k_work_reschedule(&connect_work, K_SECONDS(2));
}
