#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_err.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "soc/rtc.h"

#include "radio.h"

enum {
    MODE_DRIFT,
    MODE_ALWAYS_ON_RX,
    MODE_FULL_WINDOW,
    MODE_EARLY_STOP,
};

static const uint8_t channels[BEES_NODES] = {15, 20, 25};
static const uint8_t node = CONFIG_BEES_NODE_ID;
static const int mode = CONFIG_BEES_MODE;
static const int64_t period_us = 10000000;
static const int64_t attempt_us = 3500;
static const int64_t window_us = BEES_ATTEMPTS * 3500;
static const int64_t half_guard_us = CONFIG_BEES_GUARD_US / 2;
static const int64_t stride_us = BEES_ATTEMPTS * 3500 + CONFIG_BEES_GUARD_US + 5000;
static const int64_t first_slot_us = 300000;
static const uint8_t idle_channel = 26;

/* The maximum 360-round trial lasts 3.6 billion µs, inside the uint32_t range. */
typedef struct {
    uint32_t elapsed_us;
    uint32_t tx_us;
    uint32_t rx_data_us;
    uint32_t rx_guard_us;
    uint32_t sleep_us;
    uint32_t max_abs_skew_us;
    uint32_t max_wake_error_us;
    uint32_t tx_packets;
    uint32_t tx_failures;
    uint32_t rx_packets;
    uint32_t duplicates;
    uint32_t sync_seen;
    uint32_t sync_missed;
    uint32_t sleep_errors;
    uint32_t rx_overruns;
    uint32_t slow_clock;
    uint32_t group_rounds;
    uint32_t group_mask;
} results_t;

enum { REPORT_CHUNKS = (sizeof(results_t) + BEES_CHUNK_SIZE - 1) / BEES_CHUNK_SIZE };

typedef struct {
    results_t values;
    uint8_t chunks;
} peer_report_t;

typedef struct {
    uint8_t kind;
    uint8_t origin;
    uint16_t round;
} message_tag_t;

static results_t stats;
static message_tag_t seen[32];
static unsigned int seen_count;
static unsigned int seen_next;
static uint32_t session;
static int64_t epoch_us;
static int64_t offset_us;

static const uint32_t trial_settings[] = {
    CONFIG_BEES_MODE, CONFIG_BEES_ROUNDS, CONFIG_BEES_SYNC_SECONDS,
    CONFIG_BEES_GUARD_US, CONFIG_BEES_LINK_MIDPOINT_US,
#ifdef CONFIG_BEES_PAD_RX
    1 |
#else
    0 |
#endif
#ifdef CONFIG_BEES_GROUP_TRAFFIC
    2,
#else
    0,
#endif
};
_Static_assert(sizeof(trial_settings) == BEES_CHUNK_SIZE, "Bootstrap settings must fit");

static uint32_t magnitude(int64_t v)
{
    const uint64_t u = (uint64_t)llabs(v);
    return u > UINT32_MAX ? UINT32_MAX : (uint32_t)u;
}

static void remember_max(uint32_t *maximum, int64_t value)
{
    const uint32_t absolute = magnitude(value);
    if (absolute > *maximum) {
        *maximum = absolute;
    }
}

static bool accept_once(const bees_packet_t *packet)
{
    for (unsigned int i = 0; i < seen_count; ++i) {
        if (seen[i].kind == packet->kind && seen[i].origin == packet->origin &&
            seen[i].round == packet->round) {
            ++stats.duplicates;
            return false;
        }
    }
    seen[seen_next] = (message_tag_t){packet->kind, packet->origin, packet->round};
    seen_next = (seen_next + 1) % (sizeof(seen) / sizeof(seen[0]));
    if (seen_count < sizeof(seen) / sizeof(seen[0])) {
        ++seen_count;
    }
    ++stats.rx_packets;
    return true;
}

static void clear_rgb_led(void)
{
    if (CONFIG_BEES_RGB_GPIO < 0) {
        return;
    }
    const rmt_tx_channel_config_t cfg = {
        .gpio_num = CONFIG_BEES_RGB_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10000000,
        .mem_block_symbols = 48,
        .trans_queue_depth = 1,
    };
    const rmt_copy_encoder_config_t copy_cfg = {};
    const rmt_transmit_config_t tx_cfg = {0};
    rmt_channel_handle_t channel = NULL;
    rmt_encoder_handle_t encoder = NULL;
    rmt_symbol_word_t off[25];
    for (unsigned int i = 0; i < 24; ++i) {
        off[i] = (rmt_symbol_word_t){.level0 = 1, .duration0 = 3, .duration1 = 9};
    }
    off[24] = (rmt_symbol_word_t){.duration0 = 1000, .duration1 = 1000};
    ESP_ERROR_CHECK(rmt_new_tx_channel(&cfg, &channel));
    ESP_ERROR_CHECK(rmt_new_copy_encoder(&copy_cfg, &encoder));
    ESP_ERROR_CHECK(rmt_enable(channel));
    ESP_ERROR_CHECK(rmt_transmit(channel, encoder, off, sizeof(off), &tx_cfg));
    ESP_ERROR_CHECK(rmt_tx_wait_all_done(channel, 100));
    ESP_ERROR_CHECK(rmt_disable(channel));
    ESP_ERROR_CHECK(rmt_del_encoder(encoder));
    ESP_ERROR_CHECK(rmt_del_channel(channel));
}

static void sleep_to(int64_t target_local)
{
    const int64_t entered = esp_timer_get_time();
    const int64_t planned_wake = target_local - 1500;
    if ((mode != MODE_DRIFT || node != 0) && planned_wake - entered > 3000) {
        ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(planned_wake - entered));
        if (esp_light_sleep_start() == ESP_OK) {
            const int64_t woke = esp_timer_get_time();
            stats.sleep_us += (uint32_t)(woke - entered);
            remember_max(&stats.max_wake_error_us, woke - planned_wake);
        } else {
            ++stats.sleep_errors;
        }
    }
    wait_local(target_local);
}

static bees_packet_t packet_new(bees_kind_t kind, uint16_t round)
{
    return (bees_packet_t){
        .kind = kind, .origin = node, .sender = node, .session = session,
        .round = round, .epoch_us = epoch_us, .ttl = BEES_NODES,
        .route_length = 1, .route = {node},
    };
}

static bees_packet_t packet_forward(bees_packet_t packet)
{
    --packet.ttl;
    if (packet.route_length < BEES_ROUTE_SIZE) {
        packet.route[packet.route_length++] = node;
    }
    packet.sender = node;
    return packet;
}

static void burst(bees_packet_t packet, int64_t local_start)
{
    for (uint8_t attempt = 0; attempt < BEES_ATTEMPTS; ++attempt) {
        wait_local(local_start + attempt * attempt_us);
        const int64_t start = esp_timer_get_time();
        packet.attempt = attempt;
        packet.stamp_us = start + offset_us;
        const bool success = radio_send(channels[node], &packet);
        radio_close();
        stats.tx_us += (uint32_t)(esp_timer_get_time() - start);
        if (success) {
            ++stats.tx_packets;
        } else {
            ++stats.tx_failures;
        }
    }
}

static bool receive_slot(int64_t slot_logical, uint8_t sender, bees_kind_t kind,
                         uint16_t round, bool early_stop, bees_reception_t *first)
{
    const int64_t slot_local = slot_logical - offset_us;
    const int64_t end_local = slot_local + window_us + half_guard_us;
    sleep_to(slot_local - half_guard_us);
    if (esp_timer_get_time() >= end_local) {
        return false;
    }
    radio_open(sender == BEES_NODES ? idle_channel : channels[sender]);
    const int64_t open = esp_timer_get_time();
    bool received = false;
    bees_reception_t rx;
    while (radio_read(&rx, end_local)) {
        const bees_packet_t *p = &rx.packet;
        if (p->session != session || p->sender != sender || p->kind != kind ||
            p->round != round || p->ttl == 0 ||
            (kind == BEES_SYNC && (p->origin != 0 || p->epoch_us != epoch_us))) {
            continue;
        }
        if (accept_once(p) && !received) {
            received = true;
            *first = rx;
            if (early_stop) {
                break;
            }
        }
    }
    radio_close();
    const int64_t close = esp_timer_get_time();
    const int64_t data_start = open > slot_local ? open : slot_local;
    const int64_t data_end = close < slot_local + window_us ? close : slot_local + window_us;
    const uint32_t data = data_end > data_start ? (uint32_t)(data_end - data_start) : 0;
    stats.rx_data_us += data;
    stats.rx_guard_us += (uint32_t)(close - open) - data;
    return received;
}

static bool bootstrap(void)
{
    const int64_t now = esp_timer_get_time();
    if (node == 0) {
        session = esp_random();
        epoch_us = now + 6000000;
        bees_packet_t boot = packet_new(BEES_BOOT, 0);
        /* Role and slow-clock source may differ. The on-air schedule must match. */
        memcpy(boot.bytes, trial_settings, sizeof(boot.bytes));
        burst(boot, now + 3000000);
        return true;
    }
    radio_open(channels[node - 1]);
    const int64_t deadline = now + 90000000;
    bees_reception_t rx;
    while (radio_read(&rx, deadline)) {
        const bees_packet_t *p = &rx.packet;
        if (p->kind != BEES_BOOT || p->origin != 0 || p->sender != node - 1 ||
            p->ttl < 2 || p->route_length != node || p->stamp_us < 0 ||
            p->epoch_us <= p->stamp_us || p->epoch_us - p->stamp_us > 4000000) {
            continue;
        }
        if (memcmp(p->bytes, trial_settings, sizeof(p->bytes)) != 0) {
            radio_close();
            puts("BEES_ERROR,board trial settings do not match root");
            return false;
        }
        radio_close();
        session = p->session;
        epoch_us = p->epoch_us;
        offset_us = p->stamp_us + CONFIG_BEES_LINK_MIDPOINT_US - rx.received_us;
        if (node == 1) {
            burst(packet_forward(*p), esp_timer_get_time() + 20000);
        }
        return true;
    }
    radio_close();
    puts("BEES_ERROR,bootstrap timed out");
    return false;
}

static bool padded(void)
{
#ifdef CONFIG_BEES_PAD_RX
    return mode == MODE_FULL_WINDOW || mode == MODE_EARLY_STOP;
#else
    return false;
#endif
}

static void send_slot(bees_packet_t packet, int64_t slot_logical)
{
    const int64_t local = slot_logical - offset_us;
    sleep_to(local);
    burst(packet, local);
}

#ifdef CONFIG_BEES_GROUP_TRAFFIC
/* The fixed 0–1–2 bench uses one landmark relay and a three-bit roster. */
static void group_exchange(int64_t start, uint16_t round)
{
    const int64_t request = start + 9 * stride_us;
    const int64_t survey = request + 2 * stride_us;
    const int64_t announce = survey + 2 * stride_us;
    const int64_t join = announce + 2 * stride_us;
    const uint32_t own = 1u << node;
    uint32_t roster = own;
    bees_reception_t rx;

    if (node == 0) {
        send_slot(packet_new(BEES_GROUP_REQUEST, round), request);
        if (receive_slot(survey + stride_us, 1, BEES_GROUP_SURVEY, round, false, &rx)) {
            roster |= rx.packet.bytes[0] & 0x07;
        }
        bees_packet_t listing = packet_new(BEES_GROUP_ANNOUNCE, round);
        listing.bytes[0] = roster;
        send_slot(listing, announce);
        if (receive_slot(join + stride_us, 1, BEES_GROUP_JOIN, round, false, &rx)) {
            roster |= rx.packet.bytes[0] & 0x07;
        }
    } else if (node == 1) {
        const bool invited = receive_slot(request, 0, BEES_GROUP_REQUEST, round, false, &rx);
        if (invited) {
            send_slot(packet_forward(rx.packet), request + stride_us);
        }
        if (receive_slot(survey, 2, BEES_GROUP_SURVEY, round, false, &rx)) {
            roster |= 1 << 2;
        }
        if (invited) {
            bees_packet_t results = packet_new(BEES_GROUP_SURVEY, round);
            results.bytes[0] = roster;
            send_slot(results, survey + stride_us);
        }
        if (receive_slot(announce, 0, BEES_GROUP_ANNOUNCE, round, false, &rx)) {
            roster = rx.packet.bytes[0] & 0x07;
            send_slot(packet_forward(rx.packet), announce + stride_us);
            uint32_t added = own & ~roster;
            if (receive_slot(join, 2, BEES_GROUP_JOIN, round, false, &rx)) {
                added |= 1 << 2;
            }
            if (added) {
                bees_packet_t correction = packet_new(BEES_GROUP_JOIN, round);
                correction.bytes[0] = added;
                send_slot(correction, join + stride_us);
                roster |= added;
            }
        }
    } else {
        if (receive_slot(request + stride_us, 1, BEES_GROUP_REQUEST, round, false, &rx)) {
            send_slot(packet_new(BEES_GROUP_SURVEY, round), survey);
        }
        if (receive_slot(announce + stride_us, 1, BEES_GROUP_ANNOUNCE, round, false, &rx)) {
            roster = rx.packet.bytes[0] & 0x07;
            if (!(roster & own)) {
                send_slot(packet_new(BEES_GROUP_JOIN, round), join);
                roster |= own;
            }
        }
    }
    stats.group_mask = roster;
    ++stats.group_rounds;
}
#endif

static void do_round(uint16_t round)
{
    const int64_t start = epoch_us + round * period_us;
    const int64_t first_slot = start + first_slot_us;
    bees_reception_t rx;
    if (round % (CONFIG_BEES_SYNC_SECONDS / 10) == 0) {
        if (node == 0) {
            sleep_to(first_slot - offset_us);
            burst(packet_new(BEES_SYNC, round), first_slot - offset_us);
        } else {
            const int64_t parent_slot = first_slot + (node - 1) * stride_us;
            if (receive_slot(parent_slot, node - 1, BEES_SYNC, round, false, &rx)) {
                const int64_t next_offset = rx.packet.stamp_us + CONFIG_BEES_LINK_MIDPOINT_US - rx.received_us;
                remember_max(&stats.max_abs_skew_us, offset_us - next_offset);
                offset_us = next_offset;
                ++stats.sync_seen;
                if (node == 1 && rx.packet.ttl > 1 && rx.packet.route_length < BEES_ROUTE_SIZE) {
                    const int64_t relay_local = first_slot + stride_us - offset_us;
                    sleep_to(relay_local);
                    burst(packet_forward(rx.packet), relay_local);
                }
            } else {
                ++stats.sync_missed;
            }
        }
    }

    if (mode != MODE_DRIFT) {
        bees_packet_t outgoing = packet_new(BEES_DATA, round);
        for (uint8_t slot = 0; slot < BEES_NODES; ++slot) {
            const int64_t time = first_slot + (2 + slot) * stride_us;
            if (slot == node) {
                const int64_t local = time - offset_us;
                sleep_to(local);
                burst(outgoing, local);
            } else if (abs((int)slot - node) == 1 &&
                       receive_slot(time, slot, BEES_DATA, round, mode == MODE_EARLY_STOP, &rx) &&
                       slot < node && node == 1 && rx.packet.ttl > 1 &&
                       rx.packet.route_length < BEES_ROUTE_SIZE) {
                outgoing = packet_forward(rx.packet);
            }
        }
        const unsigned int real_neighbors = node == 1 ? 2 : 1;
        for (unsigned int i = real_neighbors; padded() && i < 3; ++i) {
            receive_slot(first_slot + (5 + i) * stride_us, BEES_NODES, BEES_DATA, round, false, &rx);
        }
#ifdef CONFIG_BEES_GROUP_TRAFFIC
        if (round % 60 == 0) {
            group_exchange(first_slot, round);
        }
#endif
    }
    sleep_to(start + period_us - offset_us);
}

static void print_result(uint8_t board, const results_t *r)
{
    const char *const modes[] = {"clock_drift", "always_on_rx", "bees_full_window", "bees_early_stop"};
    const char *clock = "OTHER";
    if (r->slow_clock == SOC_RTC_SLOW_CLK_SRC_RC_SLOW) {
        clock = "RC_SLOW";
    } else if (r->slow_clock == SOC_RTC_SLOW_CLK_SRC_XTAL32K) {
        clock = "XTAL32K";
    }
    const uint64_t accounted = (uint64_t)r->tx_us + r->rx_data_us + r->rx_guard_us + r->sleep_us;
    const unsigned int pad_slots = padded() ? (board == 1 ? 1 : 2) : 0;
    printf("BEES_SUMMARY,%s,%u,%s,%d,%d,%d,%u",
           modes[mode], board, clock, CONFIG_BEES_ROUNDS, CONFIG_BEES_SYNC_SECONDS,
           CONFIG_BEES_GUARD_US, pad_slots);
    printf(",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32,
           r->elapsed_us, r->tx_us, r->rx_data_us, r->rx_guard_us,
           accounted <= r->elapsed_us ? r->elapsed_us - (uint32_t)accounted : UINT32_MAX, r->sleep_us);
    printf(",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32
           ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 "\n",
           r->tx_packets, r->tx_failures, r->rx_packets, r->duplicates, r->sync_seen,
           r->sync_missed, r->max_abs_skew_us, r->max_wake_error_us, r->sleep_errors);
    printf("BEES_DETAILS,%u,%" PRIu32 ",%" PRIu32 ",%" PRIu32 "\n",
           board, r->rx_overruns, r->group_rounds, r->group_mask);
}

static void send_report(uint8_t board, const results_t *result)
{
    /* Report traffic happens after the measured totals have been frozen. */
    for (unsigned int copy = 0; copy < 3; ++copy) {
        for (uint16_t i = 0; i < REPORT_CHUNKS; ++i) {
            bees_packet_t packet = packet_new(BEES_REPORT, i);
            packet.origin = board;
            const size_t start = i * BEES_CHUNK_SIZE;
            const size_t remaining = sizeof(*result) - start;
            memcpy(packet.bytes, (const uint8_t *)result + start,
                   remaining < BEES_CHUNK_SIZE ? remaining : BEES_CHUNK_SIZE);
            radio_send(channels[node], &packet);
            radio_close();
            wait_local(esp_timer_get_time() + 5000);
        }
        wait_local(esp_timer_get_time() + 40000);
    }
}

static bool complete(const peer_report_t *p)
{
    return p->chunks == (1 << REPORT_CHUNKS) - 1;
}

static void collect_reports(uint8_t sender, int64_t deadline, peer_report_t *reports)
{
    radio_open(channels[sender]);
    bees_reception_t rx;
    while (radio_read(&rx, deadline)) {
        const bees_packet_t *p = &rx.packet;
        if (p->kind != BEES_REPORT || p->session != session || p->sender != sender ||
            p->origin < sender || p->round >= REPORT_CHUNKS) {
            continue;
        }
        peer_report_t *report = &reports[p->origin];
        const size_t start = p->round * BEES_CHUNK_SIZE;
        const size_t remaining = sizeof(report->values) - start;
        memcpy((uint8_t *)&report->values + start, p->bytes,
               remaining < BEES_CHUNK_SIZE ? remaining : BEES_CHUNK_SIZE);
        report->chunks |= 1 << p->round;
    }
    radio_close();
}

void app_main(void)
{
    if (CONFIG_BEES_SYNC_SECONDS != 10 && CONFIG_BEES_SYNC_SECONDS != 60) {
        puts("BEES_ERROR,sync interval must be 10 or 60 seconds");
        return;
    }
    if (CONFIG_BEES_GUARD_US % 2) {
        puts("BEES_ERROR,total guard must be even");
        return;
    }
    clear_rgb_led();
    radio_init(node);
    puts("BEES_READY");
    fflush(stdout);

    if (mode == MODE_ALWAYS_ON_RX) {
        radio_open(channels[node]);
        const int64_t begin = esp_timer_get_time();
        const int64_t deadline = begin + CONFIG_BEES_ROUNDS * period_us;
        bees_reception_t rx;
        while (radio_read(&rx, deadline)) {
            ++stats.rx_packets;
        }
        radio_close();
        stats.elapsed_us = stats.rx_data_us = (uint32_t)(esp_timer_get_time() - begin);
        stats.slow_clock = rtc_clk_slow_src_get();
        stats.rx_overruns = radio_overruns();
        print_result(node, &stats);
    } else {
        if (!bootstrap()) {
            return;
        }
        wait_local(epoch_us - offset_us);
        const int64_t begin = esp_timer_get_time();
        const uint32_t boot_overruns = radio_overruns();
        memset(&stats, 0, sizeof(stats));
        for (uint16_t round = 0; round < CONFIG_BEES_ROUNDS; ++round) {
            do_round(round);
        }
        const int64_t end = esp_timer_get_time();
        stats.elapsed_us = (uint32_t)(end - begin);
        stats.rx_overruns = radio_overruns() - boot_overruns;
        stats.slow_clock = rtc_clk_slow_src_get();
        peer_report_t peers[BEES_NODES] = {0};
        if (node == 2) {
            wait_local(end + 1000000);
            send_report(node, &stats);
        } else if (node == 1) {
            collect_reports(2, end + 2400000, peers);
            send_report(node, &stats);
            if (complete(&peers[2])) {
                send_report(2, &peers[2].values);
            }
        } else {
            collect_reports(1, end + 5000000, peers);
            for (uint8_t peer = 1; peer < BEES_NODES; ++peer) {
                if (complete(&peers[peer])) {
                    print_result(peer, &peers[peer].values);
                } else {
                    printf("BEES_MISSING,%u\n", peer);
                }
            }
        }
        print_result(node, &stats);
    }
    puts("BEES_DONE");
    fflush(stdout);
}
