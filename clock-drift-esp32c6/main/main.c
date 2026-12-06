#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define COMMAND_BUFFER_SIZE 32

static void handle_command(const char *command)
{
    if (strcmp(command, "HELLO") == 0) {
        printf("READY\n");
        fflush(stdout);
        return;
    }

    uint32_t sequence;
    char trailing;
    if (sscanf(command, "PING,%" SCNu32 "%c", &sequence, &trailing) != 1) {
        return;
    }

    const int64_t timer_us = esp_timer_get_time();
    printf("PONG,%" PRIu32 ",%" PRId64 "\n", sequence, timer_us);
    fflush(stdout);
}

void app_main(void)
{
    usb_serial_jtag_driver_config_t config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&config));
    usb_serial_jtag_vfs_use_driver();

    printf("READY\n");
    fflush(stdout);

    char command[COMMAND_BUFFER_SIZE];
    size_t command_length = 0;
    bool discard_line = false;

    while (true) {
        char character;
        if (usb_serial_jtag_read_bytes(&character, 1, portMAX_DELAY) != 1) {
            continue;
        }

        if (character == '\r') {
            continue;
        }
        if (character == '\n') {
            if (!discard_line && command_length > 0) {
                command[command_length] = '\0';
                handle_command(command);
            }
            command_length = 0;
            discard_line = false;
        } else if (!discard_line) {
            if (command_length < sizeof(command) - 1) {
                command[command_length++] = character;
            } else {
                command_length = 0;
                discard_line = true;
            }
        }
    }
}
