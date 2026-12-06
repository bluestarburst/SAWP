#pragma once

#include <stdbool.h>
#include <stdint.h>

enum {
    BEES_NODES = 3,
    BEES_ATTEMPTS = 2,
    BEES_ROUTE_SIZE = 8,
    BEES_CHUNK_SIZE = 24,
};

typedef enum {
    BEES_BOOT = 1,
    BEES_SYNC,
    BEES_DATA,
    BEES_GROUP_REQUEST,
    BEES_GROUP_SURVEY,
    BEES_GROUP_ANNOUNCE,
    BEES_GROUP_JOIN,
    BEES_REPORT,
} bees_kind_t;

/* The bench uses the same little-endian ESP32-C6 wire format on all boards. */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t session;
    uint8_t kind;
    uint8_t origin;
    uint8_t sender;
    uint8_t attempt;
    uint16_t round;
    uint8_t ttl;
    uint8_t route_length;
    int64_t stamp_us;
    int64_t epoch_us;
    uint8_t route[BEES_ROUTE_SIZE];
    uint8_t bytes[BEES_CHUNK_SIZE];
} bees_packet_t;

_Static_assert(sizeof(bees_packet_t) == 64, "Expected a 64-byte MAC payload");

typedef struct {
    bees_packet_t packet;
    int64_t received_us;
} bees_reception_t;

void radio_init(uint8_t node);
void radio_open(uint8_t channel);
void radio_close(void);
bool radio_read(bees_reception_t *rx, int64_t deadline_us);
bool radio_send(uint8_t channel, bees_packet_t *packet);
uint32_t radio_overruns(void);
void wait_local(int64_t target_us);
