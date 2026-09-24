/*
 * BLE switch for nRF52840 on Zephyr.
 * Same name, service, characteristics and command bytes as the ESP32/Arduino
 * versions, so the Home Assistant integration works unchanged.
 *
 *   Service        0xFFF0  (0000fff0-0000-1000-8000-00805f9b34fb)
 *   Command char   0xFFF1  write: 0x01 = on, 0x00 = off
 *   State char     0xFFF2  read + notify: 0x01 / 0x00
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(mydev_switch, LOG_LEVEL_INF);

/* Use the "relay0" alias if an overlay defines one, otherwise the board's LED. */
#if DT_NODE_EXISTS(DT_ALIAS(relay0))
#define OUT_NODE DT_ALIAS(relay0)
#else
#define OUT_NODE DT_ALIAS(led0)
#endif

static const struct gpio_dt_spec out = GPIO_DT_SPEC_GET(OUT_NODE, gpios);

#define UUID_SWITCH_SVC   BT_UUID_DECLARE_16(0xFFF0)
#define UUID_COMMAND_CHR  BT_UUID_DECLARE_16(0xFFF1)
#define UUID_STATE_CHR    BT_UUID_DECLARE_16(0xFFF2)

static uint8_t state;
static bool notify_enabled;

static void set_output(bool on);

/* ---- GATT service ------------------------------------------------------ */

static ssize_t write_command(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (len != 1) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	uint8_t cmd = ((const uint8_t *)buf)[0];

	if (cmd > 0x01) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	set_output(cmd == 0x01);
	return len;
}

static ssize_t read_state(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			  void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, &state, sizeof(state));
}

static void state_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	notify_enabled = (value == BT_GATT_CCC_NOTIFY);
	LOG_INF("State notifications %s", notify_enabled ? "enabled" : "disabled");
}

/* Attribute indices: 0 service, 1-2 command, 3-4 state, 5 CCC */
BT_GATT_SERVICE_DEFINE(switch_svc,
	BT_GATT_PRIMARY_SERVICE(UUID_SWITCH_SVC),
	BT_GATT_CHARACTERISTIC(UUID_COMMAND_CHR,
			       BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE, NULL, write_command, NULL),
	BT_GATT_CHARACTERISTIC(UUID_STATE_CHR,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ, read_state, NULL, &state),
	BT_GATT_CCC(state_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

#define STATE_VALUE_ATTR (&switch_svc.attrs[4])

static void set_output(bool on)
{
	state = on ? 0x01 : 0x00;
	gpio_pin_set_dt(&out, on); /* logical level: honours ACTIVE_LOW from devicetree */
	LOG_INF("Output %s", on ? "ON" : "OFF");

	if (notify_enabled) {
		bt_gatt_notify(NULL, STATE_VALUE_ATTR, &state, sizeof(state));
	}
}

/* ---- Advertising & connections ---------------------------------------- */

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(0xFFF0)),
	/* Name in the advertisement itself so passive scanners see it too */
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static struct k_work adv_work;

static void adv_work_handler(struct k_work *work)
{
	/* On Zephyr < 4.0 use BT_LE_ADV_CONN instead of BT_LE_ADV_CONN_FAST_1 */
	int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), NULL, 0);

	if (err && err != -EALREADY) {
		LOG_ERR("Advertising failed to start (err %d)", err);
		return;
	}
	LOG_INF("Advertising as \"%s\"", CONFIG_BT_DEVICE_NAME);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err) {
		LOG_WRN("Connection failed (err 0x%02x)", err);
		return;
	}
	LOG_INF("Connected");
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("Disconnected (reason 0x%02x)", reason);
}

/* Called once the connection object is freed: safe point to advertise again. */
static void recycled(void)
{
	k_work_submit(&adv_work);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
};

int main(void)
{
	int err;

	if (!gpio_is_ready_dt(&out)) {
		LOG_ERR("Output GPIO not ready");
		return 0;
	}
	gpio_pin_configure_dt(&out, GPIO_OUTPUT_INACTIVE);

	k_work_init(&adv_work, adv_work_handler);

	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("Bluetooth init failed (err %d)", err);
		return 0;
	}

	k_work_submit(&adv_work);
	return 0;
}
