// BLE chat between two ESP32-C6 boards running this same firmware.
//
// Each board advertises a custom "chat" GATT service and scans for other
// boards advertising it. When two boards see each other, the one with the
// lower Bluetooth address connects (so they don't both try at once). Each
// board then finds the peer's "message" characteristic and sends typed lines
// to it with GATT writes. Lines received from the peer are printed to the
// serial console.
//
// Use it from the PC with:  idf.py -p /dev/ttyACM0 monitor

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static constexpr const char *DEVICE_NAME = "SAWP-chat";
static constexpr size_t MAX_LINE = 200;
static constexpr gpio_num_t STATUS_LED_GPIO = GPIO_NUM_8;
static constexpr uint32_t STATUS_LED_RESOLUTION_HZ = 10000000;
static constexpr uint32_t STATUS_LED_HALF_PERIOD_MS = 1500;

static rmt_channel_handle_t status_led_channel;
static rmt_encoder_handle_t status_led_encoder;
static const rmt_transmit_config_t status_led_tx_config = {
    .loop_count = 0,
    .flags = {.eot_level = 0, .queue_nonblocking = 0},
};

// Random 128-bit UUIDs identifying our chat service and its message characteristic.
static const ble_uuid128_t CHAT_SVC_UUID =
    BLE_UUID128_INIT(0x5a, 0x1e, 0x0c, 0x7b, 0x3d, 0x52, 0x4f, 0x9b,
                     0x8e, 0x21, 0x6a, 0xc4, 0x00, 0x01, 0x86, 0x53);
static const ble_uuid128_t CHAT_MSG_UUID =
    BLE_UUID128_INIT(0x5a, 0x1e, 0x0c, 0x7b, 0x3d, 0x52, 0x4f, 0x9b,
                     0x8e, 0x21, 0x6a, 0xc4, 0x00, 0x02, 0x86, 0x53);

// Connection state. Written by the BLE host task, read by the input loop.
static volatile uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
static volatile uint16_t peer_msg_handle = 0;  // 0 = peer's characteristic not found yet
static bool connecting = false;

static uint8_t own_addr_type;
static uint8_t own_addr[6];

// The line currently being typed. Guarded by console_lock so incoming
// messages can be printed above it without mangling it.
static SemaphoreHandle_t console_lock;
static char line[MAX_LINE + 1];
static size_t line_len = 0;

static int gap_event(struct ble_gap_event *event, void *arg);
static void start_advertising_and_scanning();

// ---------------------------------------------------------------------------
// Console helpers

static void init_status_led()
{
    rmt_tx_channel_config_t channel_config = {
        .gpio_num = STATUS_LED_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = STATUS_LED_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 1,
        .intr_priority = 0,
        .flags = {.invert_out = 0, .with_dma = 0, .allow_pd = 0, .init_level = 0},
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&channel_config, &status_led_channel));

    rmt_bytes_encoder_config_t encoder_config = {
        .bit0 = {.duration0 = 3, .level0 = 1, .duration1 = 9, .level1 = 0},
        .bit1 = {.duration0 = 9, .level0 = 1, .duration1 = 3, .level1 = 0},
        .flags = {.msb_first = 1},
    };
    ESP_ERROR_CHECK(rmt_new_bytes_encoder(&encoder_config, &status_led_encoder));
    ESP_ERROR_CHECK(rmt_enable(status_led_channel));
}

static void set_status_led(bool on)
{
    // The onboard WS2812 expects GRB byte order.
    const uint8_t red = on ? 0x20 : 0;
    const uint8_t pixel[] = {0, red, 0};
    ESP_ERROR_CHECK(rmt_transmit(status_led_channel, status_led_encoder, pixel,
                                 sizeof(pixel), &status_led_tx_config));
    ESP_ERROR_CHECK(rmt_tx_wait_all_done(status_led_channel, -1));
}

static void redraw_prompt_locked()
{
    printf("> %.*s", (int)line_len, line);
    fflush(stdout);
}

// Print a full line above the prompt, then redraw the prompt and partial input.
static void console_printf(const char *fmt, ...)
{
    xSemaphoreTake(console_lock, portMAX_DELAY);
    printf("\r\033[K");  // clear the current prompt line
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
    redraw_prompt_locked();
    xSemaphoreGive(console_lock);
}

static const char *addr_str(const uint8_t *a)
{
    static char buf[18];
    snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
             a[5], a[4], a[3], a[2], a[1], a[0]);
    return buf;
}

// ---------------------------------------------------------------------------
// GATT server: the peer writes message bytes to our characteristic.

static int on_msg_access(uint16_t, uint16_t, struct ble_gatt_access_ctxt *ctxt, void *)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    // Messages may arrive split across several writes; each ends with '\n'.
    static char rx[MAX_LINE + 1];
    static size_t rx_len = 0;

    for (const struct os_mbuf *om = ctxt->om; om != nullptr; om = SLIST_NEXT(om, om_next)) {
        for (int i = 0; i < om->om_len; i++) {
            char c = (char)om->om_data[i];
            if (c == '\n') {
                console_printf("peer: %.*s", (int)rx_len, rx);
                rx_len = 0;
            } else if (rx_len < MAX_LINE) {
                rx[rx_len++] = c;
            }
        }
    }
    return 0;
}

static const struct ble_gatt_chr_def chat_chrs[] = {
    {
        .uuid = &CHAT_MSG_UUID.u,
        .access_cb = on_msg_access,
        .arg = nullptr,
        .descriptors = nullptr,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
        .min_key_size = 0,
        .val_handle = nullptr,
        .cpfd = nullptr,
    },
    {},  // end of list
};

static const struct ble_gatt_svc_def chat_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &CHAT_SVC_UUID.u,
        .includes = nullptr,
        .characteristics = chat_chrs,
    },
    {},  // end of list
};

// ---------------------------------------------------------------------------
// GATT client: find the peer's message characteristic so we can write to it.

static int on_chr_discovered(uint16_t conn, const struct ble_gatt_error *error,
                             const struct ble_gatt_chr *chr, void *)
{
    if (error->status == 0 && chr != nullptr) {
        peer_msg_handle = chr->val_handle;
    } else if (error->status == BLE_HS_EDONE) {
        if (peer_msg_handle != 0) {
            console_printf("[chat ready - type a message and press Enter]");
        } else {
            console_printf("[peer has no chat characteristic - disconnecting]");
            ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        }
    } else {
        console_printf("[service discovery failed: %d]", error->status);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    return 0;
}

static void discover_peer_chat(uint16_t conn)
{
    int rc = ble_gattc_disc_chrs_by_uuid(conn, 1, 0xffff, &CHAT_MSG_UUID.u,
                                         on_chr_discovered, nullptr);
    if (rc != 0) {
        console_printf("[could not start discovery: %d]", rc);
    }
}

static int on_mtu_exchanged(uint16_t conn, const struct ble_gatt_error *, uint16_t, void *)
{
    discover_peer_chat(conn);
    return 0;
}

// ---------------------------------------------------------------------------
// GAP: advertising, scanning, connecting.

static bool advertises_chat_service(const struct ble_gap_disc_desc &disc)
{
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, disc.data, disc.length_data) != 0) {
        return false;
    }
    for (int i = 0; i < fields.num_uuids128; i++) {
        if (ble_uuid_cmp(&fields.uuids128[i].u, &CHAT_SVC_UUID.u) == 0) {
            return true;
        }
    }
    return false;
}

static int gap_event(struct ble_gap_event *event, void *)
{
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        if (conn_handle != BLE_HS_CONN_HANDLE_NONE || connecting) {
            return 0;
        }
        if (!advertises_chat_service(event->disc)) {
            return 0;
        }
        // Both boards see each other; only the lower address initiates.
        if (memcmp(own_addr, event->disc.addr.val, 6) > 0) {
            return 0;
        }
        console_printf("[found %s, connecting...]", addr_str(event->disc.addr.val));
        ble_gap_disc_cancel();
        ble_gap_adv_stop();
        connecting = true;
        int rc = ble_gap_connect(own_addr_type, &event->disc.addr, 5000, nullptr,
                                 gap_event, nullptr);
        if (rc != 0) {
            console_printf("[connect failed to start: %d]", rc);
            connecting = false;
            start_advertising_and_scanning();
        }
        return 0;
    }

    case BLE_GAP_EVENT_CONNECT: {
        connecting = false;
        if (event->connect.status != 0) {
            console_printf("[connection failed: %d]", event->connect.status);
            start_advertising_and_scanning();
            return 0;
        }
        ble_gap_disc_cancel();  // stop scanning; advertising stops on its own

        conn_handle = event->connect.conn_handle;
        peer_msg_handle = 0;

        struct ble_gap_conn_desc desc;
        ble_gap_conn_find(conn_handle, &desc);
        console_printf("[connected to %s]", addr_str(desc.peer_id_addr.val));

        // The initiator negotiates a larger MTU first so long messages fit in
        // one packet; both sides then look up the peer's message characteristic.
        if (desc.role == BLE_GAP_ROLE_MASTER) {
            ble_gattc_exchange_mtu(conn_handle, on_mtu_exchanged, nullptr);
        } else {
            discover_peer_chat(conn_handle);
        }
        return 0;
    }

    case BLE_GAP_EVENT_DISCONNECT:
        conn_handle = BLE_HS_CONN_HANDLE_NONE;
        peer_msg_handle = 0;
        console_printf("[disconnected (reason 0x%x), searching again...]",
                       event->disconnect.reason);
        start_advertising_and_scanning();
        return 0;

    default:
        return 0;
    }
}

static void start_advertising_and_scanning()
{
    // Advertising packet: flags + our 128-bit service UUID.
    struct ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &CHAT_SVC_UUID;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    ble_gap_adv_set_fields(&fields);

    // Scan response: the device name (doesn't fit in the main packet).
    struct ble_hs_adv_fields rsp = {};
    rsp.name = (const uint8_t *)DEVICE_NAME;
    rsp.name_len = strlen(DEVICE_NAME);
    rsp.name_is_complete = 1;
    ble_gap_adv_rsp_set_fields(&rsp);

    struct ble_gap_adv_params adv_params = {};
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    int rc = ble_gap_adv_start(own_addr_type, nullptr, BLE_HS_FOREVER, &adv_params,
                               gap_event, nullptr);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        console_printf("[advertising failed: %d]", rc);
    }

    struct ble_gap_disc_params disc_params = {};
    disc_params.passive = 1;
    disc_params.filter_duplicates = 1;
    rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &disc_params, gap_event, nullptr);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        console_printf("[scanning failed: %d]", rc);
    }
}

static void on_sync()
{
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &own_addr_type);
    ble_hs_id_copy_addr(own_addr_type, own_addr, nullptr);
    console_printf("[this board is %s, searching for a peer...]", addr_str(own_addr));
    start_advertising_and_scanning();
}

static void on_reset(int reason)
{
    console_printf("[BLE host reset, reason %d]", reason);
}

static void ble_host_task(void *)
{
    nimble_port_run();  // returns only when nimble_port_stop() is called
    nimble_port_freertos_deinit();
}

// ---------------------------------------------------------------------------
// Sending

static void send_line(const char *text, size_t len)
{
    uint16_t conn = conn_handle;
    uint16_t handle = peer_msg_handle;
    if (conn == BLE_HS_CONN_HANDLE_NONE || handle == 0) {
        console_printf("[not connected - message not sent]");
        return;
    }

    // Append '\n' as the end-of-message marker, then send in MTU-sized chunks.
    char buf[MAX_LINE + 1];
    memcpy(buf, text, len);
    buf[len++] = '\n';

    size_t chunk = ble_att_mtu(conn) - 3;
    for (size_t off = 0; off < len; off += chunk) {
        size_t n = (len - off < chunk) ? len - off : chunk;
        int rc = ble_gattc_write_no_rsp_flat(conn, handle, buf + off, n);
        if (rc != 0) {
            console_printf("[send failed: %d]", rc);
            return;
        }
    }
}

// ---------------------------------------------------------------------------

extern "C" void app_main(void)
{
    esp_err_t err = nvs_flash_init();  // NimBLE stores PHY calibration in NVS
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // Use the USB-Serial-JTAG driver so we can do blocking reads of keystrokes.
    console_lock = xSemaphoreCreateMutex();
    usb_serial_jtag_driver_config_t usb_cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb_cfg));
    usb_serial_jtag_vfs_use_driver();

    init_status_led();
    set_status_led(false);

    // Keep the stack's own logging quiet so it doesn't clutter the chat.
    esp_log_level_set("NimBLE", ESP_LOG_WARN);

    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_gatts_count_cfg(chat_svcs));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(chat_svcs));
    ble_svc_gap_device_name_set(DEVICE_NAME);
    ble_att_set_preferred_mtu(247);

    nimble_port_freertos_init(ble_host_task);

    // Input loop: read keystrokes, echo them, send the line on Enter.
    bool last_was_cr = false;
    bool status_led_on = false;
    const TickType_t led_half_period = pdMS_TO_TICKS(STATUS_LED_HALF_PERIOD_MS);
    TickType_t last_led_toggle = xTaskGetTickCount();
    while (true) {
        TickType_t elapsed = xTaskGetTickCount() - last_led_toggle;
        if (elapsed >= led_half_period) {
            status_led_on = !status_led_on;
            set_status_led(status_led_on);
            last_led_toggle = xTaskGetTickCount();
            elapsed = 0;
        }

        char c;
        if (usb_serial_jtag_read_bytes(&c, 1, led_half_period - elapsed) != 1) {
            continue;
        }

        if (c == '\n' && last_was_cr) {  // treat CRLF as one Enter
            last_was_cr = false;
            continue;
        }
        last_was_cr = (c == '\r');

        if (c == '\r' || c == '\n') {
            xSemaphoreTake(console_lock, portMAX_DELAY);
            char text[MAX_LINE];
            size_t len = line_len;
            memcpy(text, line, len);
            line_len = 0;
            if (len > 0) {
                printf("\r\033[Kme:   %.*s\n", (int)len, text);
            }
            redraw_prompt_locked();
            xSemaphoreGive(console_lock);

            if (len > 0) {
                send_line(text, len);
            }
        } else if (c == 0x7f || c == '\b') {  // backspace
            xSemaphoreTake(console_lock, portMAX_DELAY);
            if (line_len > 0) {
                line_len--;
                printf("\b \b");
                fflush(stdout);
            }
            xSemaphoreGive(console_lock);
        } else if (c >= 0x20 && c < 0x7f) {  // printable ASCII
            xSemaphoreTake(console_lock, portMAX_DELAY);
            if (line_len < MAX_LINE) {
                line[line_len++] = c;
                putchar(c);
                fflush(stdout);
            }
            xSemaphoreGive(console_lock);
        }
    }
}
