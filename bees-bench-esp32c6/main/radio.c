#include "radio.h"

#include <string.h>

#include "esp_err.h"
#include "esp_ieee802154.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

enum {
    MAC_BYTES = 9,
    FCS_BYTES = 2,
    PSDU_BYTES = MAC_BYTES + sizeof(bees_packet_t) + FCS_BYTES,
    PAN = 0xbee5,
    BENCH_MAGIC = 0x31454542, /* BEE1 */
};

static QueueHandle_t rx_queue;
static SemaphoreHandle_t tx_done;
static volatile bool tx_success;
static volatile uint32_t dropped;
static uint8_t sequence;

void wait_local(int64_t target_us)
{
    for (;;) {
        const int64_t remaining = target_us - esp_timer_get_time();
        if (remaining <= 0) {
            return;
        }
        if (remaining > 2000) {
            vTaskDelay(pdMS_TO_TICKS((remaining - 1000) / 1000));
        } else {
            esp_rom_delay_us((uint32_t)remaining);
        }
    }
}

void esp_ieee802154_receive_done(uint8_t *frame, esp_ieee802154_frame_info_t *info)
{
    (void)info;
    const int64_t arrival = esp_timer_get_time();
    BaseType_t woken = pdFALSE;
    /* MAC data, no ACK, compressed PAN, short source/destination addresses. */
    if (frame[0] == PSDU_BYTES && frame[1] == 0x41 && frame[2] == 0x88 &&
        frame[4] == (PAN & 0xff) && frame[5] == (PAN >> 8) &&
        frame[6] == 0xff && frame[7] == 0xff) {
        bees_reception_t rx = {.received_us = arrival};
        memcpy(&rx.packet, frame + 1 + MAC_BYTES, sizeof(rx.packet));
        if (rx.packet.magic == BENCH_MAGIC &&
            rx.packet.sender < BEES_NODES && rx.packet.origin < BEES_NODES &&
            rx.packet.sender + 1 == frame[8] && frame[9] == 0 &&
            rx.packet.stamp_us >= 0 && rx.packet.stamp_us < (INT64_C(1) << 50) &&
            rx.packet.epoch_us >= 0 && rx.packet.epoch_us < (INT64_C(1) << 50) &&
            rx.packet.route_length <= BEES_ROUTE_SIZE &&
            rx.packet.attempt < BEES_ATTEMPTS &&
            xQueueSendFromISR(rx_queue, &rx, &woken) != pdTRUE) {
            ++dropped;
        }
    }
    esp_ieee802154_receive_handle_done(frame);
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

static void finish_tx(bool success)
{
    BaseType_t woken = pdFALSE;
    tx_success = success;
    xSemaphoreGiveFromISR(tx_done, &woken);
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

void esp_ieee802154_transmit_done(const uint8_t *frame, const uint8_t *ack,
                                esp_ieee802154_frame_info_t *info)
{
    (void)frame;
    (void)info;
    if (ack) {
        esp_ieee802154_receive_handle_done(ack);
    }
    finish_tx(true);
}

void esp_ieee802154_transmit_failed(const uint8_t *frame, esp_ieee802154_tx_error_t error)
{
    (void)frame;
    (void)error;
    finish_tx(false);
}

void radio_init(uint8_t node)
{
    rx_queue = xQueueCreate(16, sizeof(bees_reception_t));
    tx_done = xSemaphoreCreateBinary();
    configASSERT(rx_queue && tx_done);
    ESP_ERROR_CHECK(esp_ieee802154_enable());
    ESP_ERROR_CHECK(esp_ieee802154_set_panid(PAN));
    ESP_ERROR_CHECK(esp_ieee802154_set_short_address(node + 1));
    ESP_ERROR_CHECK(esp_ieee802154_set_txpower(0));
}

void radio_open(uint8_t channel)
{
    xQueueReset(rx_queue);
    ESP_ERROR_CHECK(esp_ieee802154_set_channel(channel));
    ESP_ERROR_CHECK(esp_ieee802154_set_rx_when_idle(true));
    ESP_ERROR_CHECK(esp_ieee802154_receive());
}

void radio_close(void)
{
    ESP_ERROR_CHECK(esp_ieee802154_sleep());
}

bool radio_read(bees_reception_t *rx, int64_t deadline_us)
{
    for (;;) {
        const int64_t remaining = deadline_us - esp_timer_get_time();
        if (remaining <= 0) {
            return false;
        }
        if (remaining >= 2000) {
            if (xQueueReceive(rx_queue, rx, pdMS_TO_TICKS((remaining - 1000) / 1000))) {
                return rx->received_us < deadline_us;
            }
        } else if (xQueueReceive(rx_queue, rx, 0)) {
            return rx->received_us < deadline_us;
        } else {
            esp_rom_delay_us(80);
        }
    }
}

bool radio_send(uint8_t channel, bees_packet_t *packet)
{
    packet->magic = BENCH_MAGIC;
    uint8_t frame[1 + PSDU_BYTES] = {
        PSDU_BYTES, 0x41, 0x88, sequence++, PAN & 0xff, PAN >> 8,
        0xff, 0xff, packet->sender + 1, 0,
    };
    memcpy(frame + 1 + MAC_BYTES, packet, sizeof(*packet));
    ESP_ERROR_CHECK(esp_ieee802154_set_channel(channel));
    ESP_ERROR_CHECK(esp_ieee802154_set_rx_when_idle(false));
    /* No CCA or ACK for the scheduled bench burst. The frame stays live until the ISR finishes. */
    if (esp_ieee802154_transmit(frame, false) != ESP_OK) {
        return false;
    }
    ESP_ERROR_CHECK(xSemaphoreTake(tx_done, pdMS_TO_TICKS(30)) ? ESP_OK : ESP_ERR_TIMEOUT);
    return tx_success;
}

uint32_t radio_overruns(void)
{
    return dropped;
}
