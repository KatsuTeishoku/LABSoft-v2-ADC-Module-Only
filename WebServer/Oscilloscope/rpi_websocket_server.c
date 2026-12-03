/*
 * Libwebsockets-based WebSocket server for Raspberry Pi ADC streaming
 *
 * Copyright (c) 2024 Jeremy P Bentham
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * v0.10 JPB 17/3/24 Initial release
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include "rpi_dma_utils.h"
#include <libwebsockets.h>

#define VERSION "0.20"
#define PORT 8080
#define BUFFER_SIZE 1024
#define MAX_CLIENTS 10

// ADC definitions (from rpi_adc_stream.c)
#define ADC_VREF        5.0
#define ADC_VOLTAGE(v)  ((double)(v) * ADC_VREF / 4096.0)
#define ADC1_RAW_VAL(d) (((uint16_t)((d) >> 16) >> 2) & 0x0FFF)
#define ADC2_RAW_VAL(d) (((uint16_t)((d) & 0xFFFF) >> 2) & 0x0FFF)
#define SAMPLE_RATE     200000
#define MAX_SAMPS       2048
#define SAMP_SIZE       4

#define USEC_TIME       0x04
#define ADC_RAW_LEN     4
#define ADC_REQUEST(chan) {1, 0x80 | ((chan) << 6), 0, 0}

// Global variables
static int running = 1;
static struct lws_context *context;
static struct lws **wsi_list;
static int client_count = 0;
static MEM_MAP vc_mem;
MEM_MAP gpio_regs, dma_regs, clk_regs, pwm_regs, spi_regs, usec_regs;
static uint32_t samp_total = 0;
static uint32_t buff_used = 0;

// Forward declarations
void terminate(int sig);
void map_devices(void);
void adc_get_dual_sample(uint16_t *adc1_val, uint16_t *adc2_val);
void init_spi(int hz);
void spi_cs(int set);
void spi_xfer(uint8_t *txd, uint8_t *rxd, int len);
void spi_disable(void);

// Callback function for WebSocket connections
static int callback_adc_server(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len)
{
    int i;

    switch (reason) {
        case LWS_CALLBACK_ESTABLISHED:
            // Add client to list
            for (i = 0; i < MAX_CLIENTS; i++) {
                if (wsi_list[i] == NULL) {
                    wsi_list[i] = wsi;
                    client_count++;
                    lwsl_notice("Client connected, count: %d\n", client_count);
                    break;
                }
            }
            break;

        case LWS_CALLBACK_CLOSED:
            // Remove client from list
            for (i = 0; i < MAX_CLIENTS; i++) {
                if (wsi_list[i] == wsi) {
                    wsi_list[i] = NULL;
                    client_count--;
                    lwsl_notice("Client disconnected, count: %d\n", client_count);
                    break;
                }
            }
            break;

        default:
            break;
    }

    return 0;
}

// Protocols supported by the server
static struct lws_protocols protocols[] = {
    {
        "adc-stream",
        callback_adc_server,
        0,
        BUFFER_SIZE,
    },
    { NULL, NULL, 0, 0 } // Termination
};

// Signal handler for clean shutdown
void terminate(int sig)
{
    running = 0;
    lwsl_notice("Terminating server...\n");
}

// Send data to all connected clients
static void send_to_all_clients(const char *data, size_t length)
{
    int i;
    unsigned char buffer[LWS_PRE + BUFFER_SIZE];
    size_t payload_length;

    if (client_count == 0 || length > BUFFER_SIZE) {
        return;
    }

    payload_length = length;
    memcpy(&buffer[LWS_PRE], data, payload_length);

    for (i = 0; i < MAX_CLIENTS; i++) {
        if (wsi_list[i]) {
            lws_write(wsi_list[i], &buffer[LWS_PRE], payload_length, LWS_WRITE_TEXT);
        }
    }
}

// Format ADC data as JSON
static int format_adc_data(char *buffer, size_t buffer_size,
                           uint32_t samp_total, uint16_t adc1_val, uint16_t adc2_val,
                           uint32_t elapsed, uint32_t buff_used)
{
    char adc1_bin[13], adc2_bin[13];
    int i;

    // Convert ADC values to binary strings
    for (i = 0; i < 12; i++) {
        adc1_bin[i] = (adc1_val & (1 << (11 - i))) ? '1' : '0';
        adc2_bin[i] = (adc2_val & (1 << (11 - i))) ? '1' : '0';
    }
    adc1_bin[12] = '\0';
    adc2_bin[12] = '\0';

    return snprintf(buffer, buffer_size,
                    "{\"samp_total\":%u,"
                    "\"adc1_val\":%u,"
                    "\"adc1_bin\":\"%s\","
                    "\"adc1_vol\":%.9f,"
                    "\"adc2_val\":%u,"
                    "\"adc2_bin\":\"%s\","
                    "\"adc2_vol\":%.9f,"
                    "\"elapsed\":%u,"
                    "\"buff_used\":%u}\n",
                    samp_total, adc1_val, adc1_bin, ADC_VOLTAGE(adc1_val),
                    adc2_val, adc2_bin, ADC_VOLTAGE(adc2_val), elapsed, buff_used);
}

int main(int argc, char *argv[])
{
    struct lws_context_creation_info info;
    int n = 0;
    char buffer[BUFFER_SIZE];
    int buffer_length;
    uint16_t adc1_val, adc2_val;
    uint32_t t_start, t_end, elapsed;

    // Initialize Libwebsockets logging
    lws_set_log_level(LLL_NOTICE | LLL_ERR | LLL_WARN, NULL);

    // Create client list
    wsi_list = (struct lws **)calloc(MAX_CLIENTS, sizeof(struct lws *));
    if (!wsi_list) {
        lwsl_err("Failed to allocate client list\n");
        return 1;
    }

    // Initialize signal handling
    signal(SIGINT, terminate);
    signal(SIGTERM, terminate);

    // Map devices and initialize SPI
    map_devices();
    map_uncached_mem(&vc_mem, PAGE_SIZE + (MAX_SAMPS * SAMP_SIZE * 2));
    init_spi(1000000); // 1 MHz SPI

    // WebSocket server initialization
    memset(&info, 0, sizeof(info));
    info.port = PORT;
    info.protocols = protocols;
    info.gid = -1;
    info.uid = -1;
    info.options = LWS_SERVER_OPTION_VALIDATE_UTF8;

    context = lws_create_context(&info);
    if (!context) {
        lwsl_err("Failed to create Libwebsockets context\n");
        return 1;
    }

    lwsl_notice("RPi ADC WebSocket Server v%s\n", VERSION);
    lwsl_notice("Listening on port %d...\n", PORT);

    // Main event loop
    while (running) {
        // Handle WebSocket events
        n = lws_service(context, 0);
        if (n < 0) {
            break;
        }

        // Get ADC sample with timing
        t_start = *REG32(usec_regs, USEC_TIME);
        adc_get_dual_sample(&adc1_val, &adc2_val);
        t_end = *REG32(usec_regs, USEC_TIME);
        elapsed = t_end - t_start;

        // Increment counters
        samp_total++;
        buff_used += SAMP_SIZE;

        // Format and send data
        buffer_length = format_adc_data(buffer, BUFFER_SIZE,
                                       samp_total, adc1_val, adc2_val,
                                       elapsed, buff_used);

        if (buffer_length > 0 && buffer_length < BUFFER_SIZE) {
            send_to_all_clients(buffer, buffer_length);
        }

        // Control sample rate
        usleep(1000000 / 100); // ~100 Hz
    }

    // Cleanup
    lws_context_destroy(context);
    free(wsi_list);
    spi_disable();
    unmap_periph_mem(&vc_mem);
    unmap_periph_mem(&usec_regs);
    unmap_periph_mem(&pwm_regs);
    unmap_periph_mem(&clk_regs);
    unmap_periph_mem(&spi_regs);
    unmap_periph_mem(&dma_regs);
    unmap_periph_mem(&gpio_regs);

    lwsl_notice("Server terminated\n");

    return 0;
}

// Error handling required by rpi_dma_utils.c
void fail(char *fm, ...)
{
    printf("%s\n", fm);
    exit(1);
}

// Map physical devices to virtual memory
void map_devices(void)
{
    map_periph(&gpio_regs, (void *)GPIO_BASE, PAGE_SIZE);
    map_periph(&dma_regs, (void *)DMA_BASE, PAGE_SIZE);
    map_periph(&spi_regs, (void *)SPI0_BASE, PAGE_SIZE);
    map_periph(&clk_regs, (void *)CLK_BASE, PAGE_SIZE);
    map_periph(&pwm_regs, (void *)PWM_BASE, PAGE_SIZE);
    map_periph(&usec_regs, (void *)USEC_BASE, PAGE_SIZE);
}

// Initialize SPI
int init_spi(int hz)
{
    int f, div = (SPI_CLOCK_HZ / hz + 1) & ~1;

    gpio_set(SPI0_CE0_PIN, GPIO_ALT0, GPIO_NOPULL);
    gpio_set(SPI0_CE1_PIN, GPIO_ALT0, GPIO_NOPULL);
    gpio_set(SPI0_MISO_PIN, GPIO_ALT0, GPIO_PULLUP);
    gpio_set(SPI0_MOSI_PIN, GPIO_ALT0, GPIO_NOPULL);
    gpio_set(SPI0_SCLK_PIN, GPIO_ALT0, GPIO_NOPULL);
    while (div==0 || (f = SPI_CLOCK_HZ/div) > MAX_SPI_FREQ)
        div += 2;
    *REG32(spi_regs, SPI_CS) = 0x30;
    *REG32(spi_regs, SPI_CLK) = div;
    return(f);
}

// Set or clear SPI chip select
void spi_cs(int set)
{
    uint32_t csval = *REG32(spi_regs, SPI_CS);

    *REG32(spi_regs, SPI_CS) = set ? csval | 0x80 : csval & ~0x80;
}

// Transfer SPI data
void spi_xfer(uint8_t *txd, uint8_t *rxd, int len)
{
    while (len--)
    {
        *REG8(spi_regs, SPI_FIFO) = *txd++;
        while((*REG32(spi_regs, SPI_CS) & (1<<17)) == 0) ;
        *rxd++ = *REG32(spi_regs, SPI_FIFO);
    }
}

// Disable SPI
void spi_disable(void)
{
    *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR;
    *REG32(spi_regs, SPI_CS) = 0;
}

// Get sample from both ADCs
void adc_get_dual_sample(uint16_t *adc1_val, uint16_t *adc2_val)
{
    uint8_t txdata[ADC_RAW_LEN] = {0xFF, 0xFF, 0x00, 0x00};  // MOSI HIGH then LOW
    uint8_t rxdata[ADC_RAW_LEN];

    spi_cs(1);
    spi_xfer(txdata, rxdata, sizeof(txdata));
    spi_cs(0);
    
    // Combine bytes into 32-bit word
    uint32_t raw32 = (rxdata[0] << 24) | (rxdata[1] << 16) | (rxdata[2] << 8) | rxdata[3];
    
    // Extract ADC1 (upper 16 bits) and ADC2 (lower 16 bits)
    *adc1_val = ADC1_RAW_VAL(raw32);
    *adc2_val = ADC2_RAW_VAL(raw32);
}