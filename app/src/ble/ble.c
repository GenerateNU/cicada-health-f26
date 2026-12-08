#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <ble/ble.h>
#include <ble/storage.h>
#include "states.h"
#include "uart.h"

/*Servie UUID: 117173dc-c238-48d4-9b70-88b48f3134b1*/
#define BT_UUID_PMIC_SVC_VAL  BT_UUID_128_ENCODE(0x117173dc, 0xc238, 0x48d4, 0x9b70, 0x88b48f3134b)
#define BT_UUID_PMIC_SVC      BT_UUID_DECLARE_128(BT_UUID_PMIC_SVC_VAL)

/*PMIC characteristic UUID: 637a4ded-0584-4456-9735-ee98f4564d57 */
#define BT_UUID_PMIC_CHAR_VAL BT_UUID_128_ENCODE(0x637a4ded, 0x0584, 0x4456, 0x9735, 0xee98f4564d57)
#define BT_UUID_PMIC_CHAR     BT_UUID_DECLARE_128(BT_UUID_PMIC_CHAR_VAL)

/* CTRL UUID: 6c50dfe2-646c-4117-b977-b3855939271b*/
#define BT_UUID_PMIC_CTRL_VAL BT_UUID_128_ENCODE(0x6c50dfe2, 0x646c, 0x4117, 0xb977, 0xb3855939271b)
#define BT_UUID_PMIC_CTRL     BT_UUID_DECLARE_128(BT_UUID_PMIC_CTRL_VAL)

#define NOTIFY_INTERVAL 500

/* Callbacks only post events; never call sm_* (see sm_mutex in states.c). */

static bool notify_enabled;

/* The current connection (one reference held), or NULL. Set by the BT
 * callbacks; read by the state and data threads under conn_lock. */
static struct bt_conn *cur_conn;
static struct k_spinlock conn_lock;

/* Given when the phone enables notifications; reset on each connection. */
static K_SEM_DEFINE(subscribed_sem, 0, 1);

/* Set while PAIRING wants to advertise (used to restart advertising after a
 * failed connection attempt). */
static atomic_t adv_wanted = ATOMIC_INIT(0);

/* Set from disconnected() until recycled(): the old connection object is not
 * free yet, so bt_le_adv_start() may fail (-ENOMEM / -ECONNREFUSED). */
static atomic_t awaiting_recycle = ATOMIC_INIT(0);

/* Set when ble_adv_start() was called while awaiting_recycle: advertising is
 * started from adv_deferred_work once the connection is recycled. Whoever
 * clears it (atomic_cas 1 -> 0) starts advertising. */
static atomic_t adv_pending = ATOMIC_INIT(0);

/* HCI reason of the last disconnect, for logging (ble_last_disconnect_reason()). */
static atomic_t last_disconnect_reason = ATOMIC_INIT(0);

/* Link status reported to the case (ble field of the case link frame).
 * Changed by the BT callbacks, the workqueue and the state/data threads, so
 * the check and the case link update happen under one lock. */
static enum ble_state link_status = BLE_OFF;
static K_MUTEX_DEFINE(status_lock);

/* Report `next` to the case; if `only_from` is not NULL, only when the
 * current status is one of `n` values in it. Wakes the UART thread on change. */
static void status_set_from(enum ble_state next, const enum ble_state *only_from, size_t n)
{
    k_mutex_lock(&status_lock, K_FOREVER);
    bool ok = (only_from == NULL);

    for (size_t i = 0; !ok && i < n; i++) {
        ok = (link_status == only_from[i]);
    }
    if (ok && link_status != next) {
        printk("BLE: case status %d -> %d\n", link_status, next);
        link_status = next;
        case_link_update_ble(next);
    }
    k_mutex_unlock(&status_lock);
}

static void status_set(enum ble_state next)
{
    status_set_from(next, NULL, 0);
}

void ble_status_clear(void)
{
    status_set(BLE_OFF);
}

void ble_status_init(void)
{
    status_set(BLE_INIT);
}

struct pack_ctx {
    uint8_t pkt[244];
    uint16_t len;
    uint16_t max;
};

static const struct bt_data test_data[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR),
    BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static __maybe_unused ssize_t read_pmic(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                         void *buf, uint16_t len, uint16_t offset)
{
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &test_data, sizeof(test_data));
}

K_MSGQ_DEFINE(cmd_q, sizeof(uint8_t), 4, 1);

static ssize_t ctrl_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                          const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
    k_msgq_put(&cmd_q, buf, K_NO_WAIT);
    return len;
}

static void data_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value){
    printk("enable notfications \n");
    notify_enabled = (value == BT_GATT_CCC_NOTIFY);
    if (notify_enabled) {
        k_sem_give(&subscribed_sem);
    }
}

BT_GATT_SERVICE_DEFINE(
    pmic_service, BT_GATT_PRIMARY_SERVICE(BT_UUID_PMIC_SVC),

    //notify from device to phone
    BT_GATT_CHARACTERISTIC(BT_UUID_PMIC_CHAR,
                           BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_NONE,
                           NULL, NULL, NULL),
    BT_GATT_CCC(data_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

    //phone to device
    BT_GATT_CHARACTERISTIC(BT_UUID_PMIC_CTRL,
                           BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_WRITE,
                           NULL, ctrl_write, NULL),
);

/* Runs in BT callbacks: only post, never transition. */
static void ble_post(system_event_t evt)
{
    if (k_msgq_put(&event_queue, &evt, K_NO_WAIT) != 0) {
        printk("BLE: queue full, dropped event %d\n", evt);
    }
}

static void adv_restart(struct k_work *work)
{
    if (!atomic_get(&adv_wanted)) {
        return;
    }

    int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, test_data, ARRAY_SIZE(test_data), NULL, 0);
    if (err) {
        printk("Advertising failed to restart (err %d) \n", err);
    } else {
        printk("Advertising restarted \n");
        status_set(BLE_ADVERTISING);
    }
}

static K_WORK_DEFINE(adv_work, adv_restart);

/* Start advertising that ble_adv_start() put off until the old connection
 * was recycled. On failure, post the same error pairing_entry() would. */
static void adv_deferred_start(struct k_work *work)
{
    ARG_UNUSED(work);

    if (!atomic_get(&adv_wanted)) {
        return;     /* PAIRING was left in the meantime */
    }

    int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, test_data, ARRAY_SIZE(test_data), NULL, 0);
    if (err) {
        printk("Advertising failed to start after recycle (err %d) \n", err);
        ble_post(EVT_PAIRING_TIMEOUT);
    } else {
        printk("Advertising started (after recycle) \n");
        status_set(BLE_ADVERTISING);
    }
}

static K_WORK_DEFINE(adv_deferred_work, adv_deferred_start);

static void connected(struct bt_conn *conn, uint8_t err)
{
    if (err) {
        printk("Connection failed (err %u)\n", err);
        k_work_submit(&adv_work);   /* keep advertising while PAIRING */
        return;
    }

    printk("Connected\n");

    k_spinlock_key_t key = k_spin_lock(&conn_lock);
    if (cur_conn == NULL) {
        cur_conn = bt_conn_ref(conn);
    }
    k_spin_unlock(&conn_lock, key);

    notify_enabled = false;
    k_sem_reset(&subscribed_sem);
    status_set(BLE_CONNECTED);
    ble_post(EVT_BLE_CONNECTED);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
    printk("Disconnected (reason %u)\n", reason);

    struct bt_conn *old = NULL;
    k_spinlock_key_t key = k_spin_lock(&conn_lock);
    if (cur_conn == conn) {
        old = cur_conn;
        cur_conn = NULL;
    }
    k_spin_unlock(&conn_lock, key);

    /* Before our unref: recycled() can follow as soon as it drops the last one. */
    atomic_set(&awaiting_recycle, 1);
    atomic_set(&last_disconnect_reason, reason);

    if (old != NULL) {
        bt_conn_unref(old);
    }
    notify_enabled = false;

    /* A lost link shows as OFF until PAIRING advertises again; after a
     * finished transfer (we dropped the link) TRANSFER_COMPLETE stays. */
    static const enum ble_state live[] = {
        BLE_ADVERTISING, BLE_CONNECTED, BLE_TRANSFERRING,
    };
    status_set_from(BLE_OFF, live, ARRAY_SIZE(live));
    ble_post(EVT_BLE_DISCONNECTED);
}

static void recycled(void)
{
    printk("Recycled\n");

    atomic_set(&awaiting_recycle, 0);
    if (atomic_cas(&adv_pending, 1, 0)) {
        k_work_submit(&adv_deferred_work);
    }
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected = connected,
    .disconnected = disconnected,
    .recycled = recycled,
};

/* A new reference to the current connection (caller unrefs), or NULL. */
static struct bt_conn *conn_get(void)
{
    struct bt_conn *conn = NULL;
    k_spinlock_key_t key = k_spin_lock(&conn_lock);
    if (cur_conn != NULL) {
        conn = bt_conn_ref(cur_conn);
    }
    k_spin_unlock(&conn_lock, key);
    return conn;
}

int ble_wait_for_command(uint8_t *cmd, k_timeout_t timeout){
    return k_msgq_get(&cmd_q, cmd, timeout);
}

int ble_wait_subscribed(k_timeout_t timeout)
{
    if (notify_enabled) {
        return 0;
    }
    return (k_sem_take(&subscribed_sem, timeout) == 0) ? 0 : -EAGAIN;
}

int ble_init(void)
{
    printk("Starting BLE \n");

    int err = bt_enable(NULL);

    if (err) {
        printk("BLE init failed (err %d) \n", err);
        return err;
    }

    printk("BLE initalized \n");
    return 0;
}

int ble_adv_start(void)
{
    atomic_set(&adv_wanted, 1);

    /* Old connection not recycled yet: let recycled() start advertising.
     * Set adv_pending before checking awaiting_recycle so a recycled() in
     * between still sees it; then claim it back if no recycle is due. */
    atomic_set(&adv_pending, 1);
    if (atomic_get(&awaiting_recycle)) {
        printk("Advertising deferred until connection is recycled \n");
        return 0;
    }
    if (!atomic_cas(&adv_pending, 1, 0)) {
        return 0;   /* recycled() claimed it and will start advertising */
    }

    int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, test_data, ARRAY_SIZE(test_data), NULL, 0);
    if (err) {
        printk("Advertising failed to start (err %d) \n", err);
        return err;
    }

    printk("Advertising started \n");
    status_set(BLE_ADVERTISING);
    return 0;
}

void ble_adv_stop(void)
{
    atomic_set(&adv_wanted, 0);
    atomic_set(&adv_pending, 0);
    (void)bt_le_adv_stop();

    /* Only if no phone connected (connected() already reported CONNECTED).
     * Also clears INIT when PAIRING ends before advertising started. */
    static const enum ble_state adv[] = { BLE_INIT, BLE_ADVERTISING };
    status_set_from(BLE_OFF, adv, ARRAY_SIZE(adv));
}

uint8_t ble_last_disconnect_reason(void)
{
    return (uint8_t)atomic_get(&last_disconnect_reason);
}

void ble_disconnect(void)
{
    struct bt_conn *conn = conn_get();

    if (conn != NULL) {
        (void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        bt_conn_unref(conn);
    }
}

int send_storage_data(void) {
    struct fcb_entry loc = {0};
    uint8_t buf[32];
    uint16_t len;
    int err = 0;
    int count = 0;
    struct bt_conn *conn = conn_get();

    if (conn == NULL) {
        printk("BLE: no connection, nothing sent \n");
        return -ENOTCONN;
    }

    status_set(BLE_TRANSFERRING);

    while (err == 0 && storage_read_next(&loc, buf, sizeof(buf), &len) == 0){
        /* Only the AFE thread writes records (struct afe_record). */
        struct afe_record r;
        char str[64];
        int message;

        if (len != sizeof(r)) {
            continue;
        }

        memcpy(&r, buf, sizeof(r));
        message = snprintk(str, sizeof(str), "t=%u i=" AFE_CURRENT_FMT,
                     r.timestamp_ms, AFE_CURRENT_ARGS(r.current_ua_e4));
        do{
            err = bt_gatt_notify(conn, &pmic_service.attrs[1], str, message);
            if (err == -ENOMEM) {
                k_sleep(K_MSEC(10));
            }
        } while (err == -ENOMEM);

        if (err == 0) {
            count++;
        }
    }

    bt_conn_unref(conn);
    printk("sent %d records (err %d) \n", count, err);

    if (err == 0) {
        status_set(BLE_TRANSFER_COMPLETE);
    } else {
        /* Back to CONNECTED unless the link already dropped (-> OFF). */
        static const enum ble_state xfer[] = { BLE_TRANSFERRING };
        status_set_from(BLE_CONNECTED, xfer, ARRAY_SIZE(xfer));
    }
    return err;
}
