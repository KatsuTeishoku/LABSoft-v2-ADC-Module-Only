// To compile
// gcc -Wall -o rpi_disp_dma rpi_disp_dma.c rpi_dma_utils.c && gcc -Wall -o rpi_adc_stream rpi_adc_stream.c rpi_dma_utils.c
// make
// make clean

// To run
// sudo ./rpi_adc_stream (if one sample ra)
// sudo ./rpi_adc_stream -c (continuous mode)
// sudo ./rpi_adc_stream -b (buffer info)
// sudo ./rpi_adc_stream_web -c -b (continuous + buffer info)

// libwebsockets (-G # = target UI fps, -O = print)
//   default / -W     : polled single-SPI (accurate dual ADS7883)
//   -D / -W -D       : paced polled batch (CPU usleep between samples)
//   -P / -W -P       : PWM hardware-paced timer + polled SPI (Tier 1 hybrid)
//   -H / -W -H       : hardware 3-DMA (LABSoft-style CB0-10; PWM-gated SPI DMA)
//                     Verification tests: docs/hw_dma_h_verification_tests.md
// Data gathering CSV (-M mode, -E file optional):
//   -M 1  per-sample timing (DG1) + -H buffer rows (DG1H)
//   -M 2  per-batch acquire+process summary (capture vs N samples)
//   -M 3  mode 2 + WebSocket publish/send/drops/RTT integration metrics
//   -M 4  per-sample timing: DG4 (-P polled SPI) or DG4H (-H hardware SPI-DMA)
//   Equations reference (LaTeX for PPT): docs/dg_gather_equations.md
//   -K <Hz>  SPI clock (default 1 MHz; clamped 10 kHz .. theoretical max SCLK = SPI_core/2)
//   -R <Hz>  initial rate; applied min(request, hw_max=SPI/32). WebClient SET overrides it unless -Z.
//   -Z       lock -R: ignore WebClient sample-rate changes (fixed-rate experiments)
//   -X <ns>  DMA overhead per sample added to the 32-clock SPI frame for the max rate (default 1250)
//   -J <0|1|2>  MISO bit delay (right shift) used to decode ADC words. Default: automatic from -K
//            (1 up to 12.5 MHz, 0 for 16.5 .. 21.5 MHz); see adc_shift_for_clock()
//   -Q <start> <stop> <step>  offline rate sweep (needs -H): captures -N samples (default 2000) x5 at
//            each rate WITHOUT the hw-max clamp and prints glitches / bad frames / achieved rate.
//            Feed a sine or DC (not a square wave).  e.g. -H -K 12500000 -Q 200000 300000 10000
//   -Y <Hz>  PWM pacing clock (default 1 MHz; auto-doubles up to 2 MHz so pwm_range stays >= 16)
// sudo ./rpi_adc_stream_web -T -H -K 20833333 -N 2000 -R 651042   (high-rate PWM pacing test)
// sudo ./rpi_adc_stream_web -W -H -K 12500000 -N 2000 -R 200000 -M 3 -E ws.csv
// sudo ./rpi_adc_stream_web -W -N 2000 -R 20000 -M 2 -E batch_metrics.csv
// sudo ./rpi_adc_stream_web -W -N 2000 -R 20000 -P -M 3 -E pwm_hybrid.csv
// sudo ./rpi_adc_stream_web -W -N 2000 -R 20000 -P -M 4 -E dg4_pwm_dma.csv
// sudo ./rpi_adc_stream_web -W -N 100 -R 10000 -M 1 -E dg1_single.csv
// sudo ./rpi_adc_stream_web -W -N 100 -R 10000 -P -M 1 -E dg1_pwm.csv
// sudo ./rpi_adc_stream_web -W -N 2000 -R 20000 -M 3 -E ws_integration.csv
// sudo ./rpi_adc_stream_web -W -N 100 -R 10000 -H -M 1 -E dg1h_ws.csv
// sudo ./rpi_adc_stream_web -N 100 -R 10000 -H -M 4 -E dg4h_offline.csv
// sudo ./rpi_adc_stream_web -N 100 -R 10000 -H -M 2 -E dg2_offline.csv
// Open adc_stream_metrics_client.html in browser for client METRICS (opcode 6)
// sudo ./rpi_adc_stream_web -W -N 2000 -R 20000 -D -O
// sudo ./rpi_adc_stream_web -N 100 -R 20000 -H
// sudo ./rpi_adc_stream_web -T -H -K 12500000 -N 100 -R 200000   (smoke + -H buffer test)
//
// Wire protocol (backward compatible with LABSoft ADCS/ADCC v1):
//   Data:  [WS_DATA_HDR 16B][samples N*4B][optional WS_DATA_TRAILER 32B]
//   Ctrl:  WS_CTRL_FRAME 20B  (START/STOP/SET/RTT/METRICS from client)
//   METRICS: client decode/render us + seq in WS_CTRL_FRAME fields
//   Status: WS_STATUS_FRAME (ADCC opcode STATUS) server -> client ACK/hello
//           v0.58+: trailing requested_rate + achieved_rate (WS_FEAT_RATE_DETAIL)
//           v0.62+: trailing rndis_tx_bps + rndis_rx_bps (WS_FEAT_RNDIS, Pi net stats)


#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <time.h>
#include <libwebsockets.h>
#include "rpi_dma_utils.h"

#define VERSION "0.66"

#define SAMPLE_RATE     200000  // Default sample rate (samples/sec) - 200 kHz
#define WS_DEFAULT_RATE 20000   /* until client SET, if -R not given on CLI */

// PWM pacing clock (iosoft mark-space); default 1 MHz, auto-raised at high -R unless -Y set
#define PWM_FREQ_DEFAULT    1000000
#define PWM_PACE_MIN_RANGE  2
#define PWM_PACE_MIN_DUTY   1
#define PWM_PACE_AUTO_MAX   2000000   /* 2 MHz: 250 MHz / 125 is exact (4 MHz would need 62.5) */
#define PWM_PACE_TARGET_RANGE 16u     /* aim for a range >= 16 so adjacent rates differ by <= ~6% */
#define PWM_VALUE           2

// ADC sample size (4 bytes for dual ADC in one 32-bit transfer)
#define ADC_RAW_LEN     4

// ADC and DAC chip-enables
#define ADC_CE_NUM      0
#define DAC_CE_NUM      1

// Definitions for 2 bytes per ADC sample (12-bit ADS7883)
// ADS7883 frame: 0 + D11..D0 + 00 (12 data bits, 2 trailing zeros in 16-bit SPI word).
// Each MISO bit passes through two 74HC00 gates (SDO -> mux -> MISO), so the data
// arrives late by an amount that depends on SCLK.  At 12.5 MHz it is one bit late:
// half = raw12 << 1, bits 15:13 = 0 and bit 0 = 0.  This shift is fixed per SPI clock,
// so use a fixed shift (adc_bit_shift) instead of guessing per sample.  Measured on
// hardware at -K 12500000 with 2.5 V in: raw half 0x0FA6 -> code 2003 (shift 1).
// Override with -J <0|1|2>.  The WebClient gets the same shift via the ADCS trailer.
#define ADC_BIT_SHIFT_DEFAULT   1u
static uint32_t adc_bit_shift = ADC_BIT_SHIFT_DEFAULT;
static int adc_bit_shift_set;       /* -J given: do not pick the shift from the SPI clock */

/*
 * Decode shift for an SPI clock.  The data lags by d (about 96 to 110 ns for the two ADCs) and
 * the number of whole bits it lags is k = round(d / T_bit), so J = 2 - k.  From the -Q sweeps:
 *   <= 12.5 MHz  : k = 1 (J = 1)            [10.4 MHz is the best centred, 12.5 MHz the weakest]
 *   13 .. 16 MHz : k flips between 1 and 2 (unstable, no good shift)
 *   17 .. 21 MHz : k = 2 (J = 0)            [17.857 MHz is the best centred]
 *   about 25 MHz : k flips between 2 and 3 (unstable)
 *   >= 31 MHz    : k >= 3, the last data bit spills into the next word (not decodable)
 */
static uint32_t adc_shift_for_clock(uint32_t spi_hz)
{
    if (spi_hz >= 16500000u && spi_hz <= 21500000u)
        return(0u);
    return(ADC_BIT_SHIFT_DEFAULT);
}

static inline uint16_t adc12_from_spi_half(uint16_t half)
{
    return (uint16_t)((half >> adc_bit_shift) & 0x0FFFu);
}

#define ADC_RAW_VAL(d)  adc12_from_spi_half((uint16_t)(d))
#define ADC1_RAW_VAL(d) adc12_from_spi_half((uint16_t)((d) >> 16))
#define ADC2_RAW_VAL(d) adc12_from_spi_half((uint16_t)((d) & 0xFFFF))

// TX pattern: MOSI HIGH first 16 SCLK (ADC1), LOW next 16 (ADC2) via NAND gates.
// Polled path sends bytes {FF,FF,00,00}. LE uint32 0x0000FFFF is those bytes in memory order
// (LABSoft txd); SPI TX DMA must use SRC_INC over 4 bytes, not a single BE 32-bit word.
#define DUAL_ADC_TX_PATTERN  0x0000FFFFu
#define DUAL_ADC_DMA_TX      DUAL_ADC_TX_PATTERN

/*
 * SPI RX DMA (DEST_INC) stores each 4-byte MISO frame as a LE uint32 in rxd[].
 * Byte-swap to match polled BE layout; extract 12-bit values once via ADC1_RAW_VAL.
 */
static inline uint32_t hw_dma_raw_from_spi(uint32_t dma_le)
{
#if defined(__GNUC__)
    return __builtin_bswap32(dma_le);
#else
    return ((dma_le & 0xFFu) << 24) | ((dma_le & 0xFF00u) << 8) |
           ((dma_le & 0xFF0000u) >> 8) | ((dma_le >> 24) & 0xFFu);
#endif
}

static void hw_dma_copy_samples(uint32_t *dst, const uint32_t *src, int nsamp)
{
    int i;

    for (i = 0; i < nsamp; i++)
        dst[i] = hw_dma_raw_from_spi(src[i]);
}

// ADC voltage reference (3.3V or 5.0V for ADS7883)
#define ADC_VREF        5.0

// Convert 12-bit ADC value to voltage
#define ADC_VOLTAGE(v)  ((double)(v) * ADC_VREF / 4096.0)

// ADC request pattern for single-channel mode (not used in dual-ADC DMA mode)
// For ADS7883: just send dummy bytes to clock out data
#define ADC_REQUEST(c)  {0xFF, 0xFF, 0x00, 0x00}

// Non-cached memory size
#define MAX_SAMPS       2048    // Increased to support 2000 samples per block
#define SAMP_SIZE       4
#define BUFF_LEN        (MAX_SAMPS * SAMP_SIZE)
#define MAX_BUFFS       2
#define VC_MEM_SIZE     (PAGE_SIZE + (BUFF_LEN * MAX_BUFFS))

// DMA control block macros
#define NUM_CBS         15          /* LABSoft cbs[15]; indices 0-10 active for -H */
#define HW_NUM_CBS      11          /* RX CB0-5 (USEC+ping-pong), TX CB6, PWM CB7-10 */
#define HW_USEC_TI      HW_SPI_RX_TI
#define REG(r, a)       REG_BUS_ADDR(r, a)
#define MEM(m, a)       MEM_BUS_ADDR(m, a)
#define CBS(n)          MEM_BUS_ADDR(mp, &dp->cbs[(n)])

// DMA transfer information for PWM and SPI
#define DMA_TI_INTEN    1u
#define PWM_TI          (DMA_DEST_DREQ | (DMA_PWM_DREQ << 16) | DMA_WAIT_RESP)
#define SPI_RX_TI       (DMA_SRCE_DREQ | (DMA_SPI_RX_DREQ << 16) | DMA_WAIT_RESP | DMA_CB_DEST_INC)
#define SPI_TX_TI       (DMA_DEST_DREQ | (DMA_SPI_TX_DREQ << 16) | DMA_WAIT_RESP | DMA_CB_SRCE_INC)
#define SPI_TX_TI_NINC  (DMA_DEST_DREQ | (DMA_SPI_TX_DREQ << 16) | DMA_WAIT_RESP)
/* LABSoft OSC_* TI flags (LAB_Constants.h) */
#define HW_PWM_TI       (DMA_DEST_DREQ | (DMA_PWM_DREQ << 16) | DMA_WAIT_RESP | DMA_TI_INTEN)
#define HW_SPI_TX_TI    (DMA_DEST_DREQ | (DMA_SPI_TX_DREQ << 16) | DMA_WAIT_RESP | DMA_CB_SRCE_INC | DMA_TI_INTEN)
#define HW_SPI_RX_TI    (DMA_SRCE_DREQ | (DMA_SPI_RX_DREQ << 16) | DMA_WAIT_RESP | DMA_CB_DEST_INC)
#define HW_SPI_RX_STA_TI (HW_SPI_RX_TI | DMA_TI_INTEN)
#define HW_SPI_CS_TA_DMA    ((1u << 7) | (1u << 11) | (1u << 8) | ADC_CE_NUM)
#define HW_SPI_CS_FIFO_RST  0x00000030u

// SPI clock frequency (runtime via -K; init_spi sets spi_freq_actual)
#define SPI_CLKS_PER_DUAL_SAMPLE  32u   /* 4 bytes = 32 SCLK edges per dual sample */
#define MIN_SPI_FREQ_HZ           10000u
#define DEFAULT_SPI_FREQ_HZ       1000000u
/*
 * -K upper cap: rpi_spi_theoretical_max_hz() = SPI core clock / 2 (min even CDIV).
 * Pi Zero 2 W @ 250 MHz core => 125 MHz max SCLK; Pi Zero @ 400 MHz model => 200 MHz.
 * R_max = f_SPI_actual / 32.  LABSoft uses 12.5 MHz; ADS7883/wiring may limit lower in practice.
 */
#define LAB_TARGET_SAMPLE_RATE_HZ 200000u


static uint32_t spi_freq_hz = DEFAULT_SPI_FREQ_HZ;     /* requested (-K) */
static uint32_t spi_freq_actual = DEFAULT_SPI_FREQ_HZ; /* measured after init_spi */
static uint32_t hw_max_sample_rate = DEFAULT_SPI_FREQ_HZ / SPI_CLKS_PER_DUAL_SAMPLE;
/* DMA/PWM allowance added to one 32-clock SPI frame when computing the max rate (-X <ns>).
 * 1000 ns allowed 266.7 kHz at 12.5 MHz, which glitched on hardware; 1250 ns caps it at 250 kHz. */
static uint32_t hw_overhead_ns = 1250;

// SPI 0 pin definitions
#define SPI0_CE0_PIN    8
#define SPI0_CE1_PIN    7
#define SPI0_MISO_PIN   9
#define SPI0_MOSI_PIN   10
#define SPI0_SCLK_PIN   11

// SPI registers and constants
#define SPI0_BASE       (PHYS_REG_BASE + 0x204000)
#define SPI_CS          0x00
#define SPI_FIFO        0x04
#define SPI_CLK         0x08
#define SPI_DLEN        0x0c
#define SPI_DC          0x14
#define SPI_FIFO_CLR    (3 << 4)
#define SPI_RX_FIFO_CLR (2 << 4)
#define SPI_TX_FIFO_CLR (1 << 4)
#define SPI_TFR_ACT     (1 << 7)
#define SPI_DMA_EN      (1 << 8)
#define SPI_AUTO_CS     (1 << 11)
#define SPI_RXD         (1 << 17)
#define SPI_CE0         0
#define SPI_CE1         1

// SPI register strings
char *spi_regstrs[] = {"CS", "FIFO", "CLK", "DLEN", "LTOH", "DC", ""};

// Microsecond timer
#define USEC_BASE       (PHYS_REG_BASE + 0x3000)
#define USEC_TIME       0x04
uint32_t usec_start;

// Buffer for streaming output, and raw Rx data
#define STREAM_BUFFLEN  200000  // Increased for larger sample blocks
char stream_buff[STREAM_BUFFLEN];
uint32_t rx_buff[MAX_SAMPS];

// fcntl constant to get free FIFO length
#define F_GETPIPE_SZ    1032

// Virtual memory pointers to access peripherals & memory
extern MEM_MAP gpio_regs, dma_regs, clk_regs, pwm_regs;
MEM_MAP vc_mem, spi_regs, usec_regs;

// File descriptor for FIFO
int fifo_fd;

// Data formats for -f option
#define FMT_USEC        1

// WebSocket streaming
#define WS_DATA_MAGIC           0x41444353u  // 'ADCS'
#define WS_TRAILER_MAGIC        0x41444354u  // 'ADCT'
#define WS_CTRL_MAGIC           0x41444343u  // 'ADCC'
#define WS_CTRL_VERSION         1
#define WS_CTRL_FLAG_CONTINUOUS 0x1u
#define WS_CTRL_FLAG_DMA        0x2u   // client requests DMA capture
#define WS_CTRL_FLAG_SINGLE     0x4u   // client requests single-sample SPI
#define WS_CTRL_FLAG_WANT_ACK   0x8u   // client wants STATUS after SET
#define WS_CTRL_FLAG_PWM_HYBRID 0x10u  // client requests PWM-paced hybrid capture
#define WS_FEAT_TRAILER         0x1u
#define WS_FEAT_RING            0x2u
#define WS_FEAT_STATUS          0x4u
#define WS_FEAT_SINGLE_DEFAULT  0x8u
#define WS_FEAT_PWM_HYBRID      0x10u
#define WS_FEAT_METRICS         0x20u
#define WS_FEAT_RATE_DETAIL     0x40u   /* STATUS has requested_rate + achieved_rate */
#define WS_FEAT_RNDIS           0x80u   /* STATUS has rndis_tx_bps + rndis_rx_bps */
#define WS_STATUS_FLAG_DMA      0x2u
#define WS_STATUS_FLAG_SINGLE   0x4u
#define WS_STATUS_FLAG_PWM_HYBRID 0x8u
#define WS_PING_INTERVAL_US     1000000u
#define WS_RING_SLOTS           4
#define WS_SERVICE_TIMEOUT_MS   10
#define WS_VREF_MV              ((uint32_t)(ADC_VREF * 1000.0 + 0.5))

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t sample_rate;
    uint32_t sample_count;
    uint32_t t0_us;
} WS_DATA_HDR;

/* Optional trailer after samples. Old clients ignore bytes past N*4. */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    uint32_t drops;
    uint32_t overruns;
    uint32_t flags;
    uint32_t period_ns;
    uint32_t vref_mv;
    uint32_t reserved;
} WS_DATA_TRAILER;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t opcode;
    uint32_t sample_rate;
    uint32_t sample_count;
    uint32_t flags;
} WS_CTRL_FRAME;

typedef struct __attribute__((packed)) {
    WS_CTRL_FRAME base;
    uint32_t seq;
    uint32_t drops;
    uint32_t overruns;
    uint32_t vref_mv;
    uint32_t max_rate;
    uint32_t max_samps;
    uint32_t features;
    uint32_t requested_rate;   /* last client SET rate (v0.58+, WS_FEAT_RATE_DETAIL) */
    uint32_t achieved_rate;    /* measured batch rate from last capture (v0.58+) */
    uint32_t rndis_tx_bps;     /* server->client link bytes/s (usb0/eth TX, v0.62+) */
    uint32_t rndis_rx_bps;     /* client->server link bytes/s (usb0/eth RX, v0.62+) */
} WS_STATUS_FRAME;

enum {
    WS_CTRL_START = 1,
    WS_CTRL_STOP = 2,
    WS_CTRL_SET = 3,
    WS_CTRL_RTT = 4,
    WS_CTRL_STATUS = 5,
    WS_CTRL_METRICS = 6   /* client -> server: decode/render timing for last ADCS frame */
};

#define WS_MAX_PAYLOAD (sizeof(WS_DATA_HDR) + (MAX_SAMPS * sizeof(uint32_t)) + sizeof(WS_DATA_TRAILER))

// Command-line variables
int in_chans=1, sample_count=0, sample_rate=SAMPLE_RATE;
int data_format, testmode, verbose, lockstep, continuous, show_buffer_info;
uint32_t pwm_range, samp_total, overrun_total, fifo_size;
static uint32_t pwm_freq_hz = PWM_FREQ_DEFAULT;
static int pwm_freq_set;
char *fifo_name;
int websocket_enabled;
int websocket_port = 8080;
int ws_print;
int ws_target_fps = 15;
int ws_target_fps_set;
int sample_rate_set;
uint32_t cli_sample_rate;       /* -R value (initial rate; locked against WebClient SET only with -Z) */
int rate_locked;                /* -Z: ignore WebClient SET rate and keep -R fixed */
static uint32_t sweep_start, sweep_stop, sweep_step;   /* -Q: offline rate sweep (0 = off) */
int ws_single;
int ws_force_dma;
int ws_force_single;
int hw_dma;                     // -H: LABSoft-style 3-DMA hardware capture
int hw_pwm_hybrid;              // -P: PWM hardware pace + polled SPI (Tier 1)
int ws_pwm_hybrid;              // runtime: PWM-paced hybrid capture active
static int hw_dma_channels_live;
static int hw_dma_sampling;

typedef struct {
    uint32_t last_seq;
    uint64_t last_ping_us;
    int ping_in_flight;
    int need_status;
} WS_CLIENT_STATE;

typedef struct {
    uint8_t data[WS_MAX_PAYLOAD];
    size_t len;
    uint32_t seq;
    uint32_t publish_done_us;   /* main thread: ws_publish_batch complete */
} WS_RING_SLOT;

static struct lws_context *ws_ctx;
static pthread_t ws_thread;
static volatile int ws_running;
static pthread_mutex_t ws_mu = PTHREAD_MUTEX_INITIALIZER;
static WS_RING_SLOT ws_ring[WS_RING_SLOTS];
static uint32_t ws_publish_seq;
static uint32_t ws_drop_total;

static pthread_mutex_t ws_ctrl_mu = PTHREAD_MUTEX_INITIALIZER;
static int ws_streaming;
static int ws_ctrl_pending;
static uint32_t ws_next_sample_rate;
static uint32_t ws_next_sample_count;
static uint32_t ws_next_flags;
static uint32_t ws_last_rtt_1e4_ms;
static uint32_t ws_exec_times[MAX_SAMPS];
static int ws_mode_pending;
static int ws_next_single;
static int ws_next_pwm_hybrid;
static uint32_t ws_requested_rate;   /* last SET request (may exceed HW max) */
static uint32_t ws_achieved_rate;     /* measured from last completed batch */

/* Thesis data-gathering CSV (-M 1|2|3|4, optional -E path) */
static int gather_mode;               /* 0=off, 1=DG1, 2=DG2, 3=DG3, 4=DG4 (-P) */
static char *gather_csv_path;
static FILE *gather_csv_fp;
static int gather_csv_header_done[5]; /* index by gather_mode (1..4) */
static int gather_dg1h_header_done;
static int gather_dg4h_header_done;
static uint32_t dg_batch_seq;
static volatile uint32_t dg_ws_send_us;
static volatile uint32_t dg_ws_send_bytes;
static volatile uint32_t dg_ws_send_seq;
static volatile uint32_t dg_status_send_us;
static volatile uint32_t dg_set_to_status_us;
static volatile uint32_t dg_last_queue_wait_us;
static volatile uint32_t dg_last_send_seq;
static volatile uint32_t dg_client_decode_us;
static volatile uint32_t dg_client_render_us;
static volatile uint32_t dg_client_metrics_seq;
static volatile uint32_t dg_client_handler_us;
static uint32_t dg_ctrl_recv_us;
static int dg_ctrl_status_pending;
static uint16_t dg_ctrl_status_opcode;
static uint32_t dg_last_publish_seq;
static uint32_t dg_last_publish_us;
static uint32_t dg_last_frame_bytes;
static uint32_t dg_emit_batch_fps_x1000;   /* per-batch fps*1000 for DG1/DG4 sample rows */
static uint32_t dg_last_ws_send_complete_us;
static uint64_t dg_paced_spi_sum;
static uint64_t dg_paced_pack_sum;
static uint64_t dg_paced_sleep_sum;
static uint32_t dg_paced_spi_min;
static uint32_t dg_paced_spi_max;

/* Deferred -M 1 rows: timestamp each iteration before wait/SPI (CSV emitted after capture). */
static uint32_t dg1_iter_us[MAX_SAMPS];
static uint32_t dg1_spi_us[MAX_SAMPS];
static uint32_t dg1_pack_us[MAX_SAMPS];
static uint32_t dg1_pace_us[MAX_SAMPS];
static uint16_t dg1_adc1[MAX_SAMPS];
static uint16_t dg1_adc2[MAX_SAMPS];

/* Deferred -M 4 rows (-P PWM hybrid: DMA-A pace ping-pong + polled SPI). */
static uint32_t dg4_iter_us[MAX_SAMPS];
static uint32_t dg4_spi_us[MAX_SAMPS];
static uint32_t dg4_pack_us[MAX_SAMPS];
static uint32_t dg4_pace_us[MAX_SAMPS];
static uint32_t dg4_pace_flag[MAX_SAMPS];
static uint16_t dg4_adc1[MAX_SAMPS];
static uint16_t dg4_adc2[MAX_SAMPS];

/* -M 1 capture_mode tags (DG1 per-sample / DG1H per-buffer) */
#define DG_CAP_SINGLE       0u
#define DG_CAP_PACED        1u
#define DG_CAP_PWM_HYBRID   2u
#define DG_CAP_HW_DMA       3u

/* Hardware DMA ping-pong timing state (-H, gather mode 1) */
static uint32_t dg_hw_last_usec_start;
static uint32_t dg_hw_last_ready_us;
static uint32_t dg_hw_buf_event_seq;

void terminate(int sig);
void map_devices(void);
void get_uncached_mem(MEM_MAP *mp, int size);
int adc_get_sample(int chan);
static uint32_t adc_get_dual_sample(uint16_t *adc1_val, uint16_t *adc2_val);
float test_pwm_frequency(MEM_MAP *mp);
float test_spi_frequency(MEM_MAP *mp);
int test_adc_dma_single(MEM_MAP *mp, uint32_t *raw_out);
static int test_hw_dma_block(MEM_MAP *mp, int nsamp, uint32_t *batch_us, uint32_t *fill_us,
                             uint32_t *fill_start_us, uint32_t *achieved_hz,
                             uint32_t *raw0, uint16_t *adc1, uint16_t *adc2);
void adc_dma_capture_paced(MEM_MAP *mp, int nsamp);
void adc_pwm_hybrid_capture(MEM_MAP *mp, int nsamp);
void adc_pwm_hybrid_pace_stop(void);
void adc_dma_init(MEM_MAP *mp, int ns, int single);
void adc_stream_start(void);
void adc_stream_wait(void);
void adc_stream_stop(void);
int adc_stream_csv(MEM_MAP *mp, char *vals, int maxlen, int nsamp);
int adc_stream_ws(MEM_MAP *mp, int nsamp);
int adc_stream_ws_dma(MEM_MAP *mp, int nsamp);
int adc_stream_ws_pwm_hybrid(MEM_MAP *mp, int nsamp);
int adc_stream_ws_single(int nsamp);
static void hw_dma_offline_gather(MEM_MAP *mp, int nsamp);
static void hw_rate_sweep(uint32_t start, uint32_t stop, uint32_t step);
void dma_wait(int chan);
void do_streaming(MEM_MAP *mp, char *vals, int maxlen, int nsamp);
int create_fifo(char *fname);
int open_fifo_write(char *fname);
int write_fifo(int fd, void *data, int dlen);
uint32_t fifo_freespace(int fd);
void destroy_fifo(char *fname, int fd);
int init_spi(int hz);
void spi_clear(void);
void spi_cs(int set);
void spi_xfer(uint8_t *txd, uint8_t *rxd, int len);
void spi_disable(void);
void spi_reset_polled(void);
void disp_spi(void);
void disp_buffer_info(int nsamp);
int ws_start(int port);
void ws_stop(void);
void ws_publish_batch(const uint32_t *samples, uint32_t count, uint32_t t0_us, uint32_t rate);
static void ws_request_settings(uint32_t rate, uint32_t count, uint32_t flags, int from_client);
static void ws_set_streaming(int on);
static uint32_t ws_measure_achieved_rate(uint32_t nsamp, uint32_t batch_us);
static uint32_t dg_measure_batch_fps_x1000(uint32_t batch_us);
static uint32_t dg_measure_batch_fps_from_rate(uint32_t achieved_rate_hz, uint32_t nsamp);
static void ws_fill_status(WS_STATUS_FRAME *st);
static int ws_ring_find(uint32_t seq, const WS_RING_SLOT **out);

static void format_timestamp(char *buf, size_t len)
{
    struct timespec ts;
    struct tm tmv;

    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tmv);
    snprintf(buf, len, "%04d-%02d-%02d %02d:%02d:%02d.%06ld",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000);
}

static uint64_t ws_now_us(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000000u) + ((uint64_t)ts.tv_nsec / 1000u);
}

static uint32_t dg_usec_now(void)
{
    return(*REG32(usec_regs, USEC_TIME));
}

static FILE *dg_output(void)
{
    if (gather_csv_fp)
        return(gather_csv_fp);
    return(stdout);
}

static void dg_open_log(void)
{
    if (!gather_csv_path || gather_csv_fp)
        return;
    gather_csv_fp = fopen(gather_csv_path, "a");
    if (!gather_csv_fp)
        fprintf(stderr, "Error: cannot open gather CSV '%s': %s\n",
                gather_csv_path, strerror(errno));
}

static void dg_close_log(void)
{
    if (gather_csv_fp)
    {
        fflush(gather_csv_fp);
        fclose(gather_csv_fp);
        gather_csv_fp = NULL;
    }
}

static void dg_theory_sample(uint32_t *theory_spi_us, uint32_t *theory_period_us,
                             uint32_t *theory_pace_us)
{
    uint32_t period = (sample_rate > 0) ? (1000000u / sample_rate) : 0;
    uint32_t spi_us = (spi_freq_actual > 0) ?
        (uint32_t)((uint64_t)SPI_CLKS_PER_DUAL_SAMPLE * 1000000ull / spi_freq_actual) : 0;

    *theory_spi_us = spi_us;
    *theory_period_us = period;
    *theory_pace_us = (period > spi_us) ? (period - spi_us) : 0u;
}

static void dg_theory_buffer(uint32_t nsamp, uint32_t *theory_capture_us,
                             uint32_t *theory_spi_sum_us, uint32_t *theory_pwm_period_us,
                             uint32_t *theory_fill_us)
{
    uint32_t theory_spi_one = (spi_freq_actual > 0) ?
        (uint32_t)((uint64_t)SPI_CLKS_PER_DUAL_SAMPLE * 1000000ull / spi_freq_actual) : 0;

    *theory_capture_us = (sample_rate > 0 && nsamp > 0) ?
        (uint32_t)((uint64_t)nsamp * 1000000ull / sample_rate) : 0;
    *theory_spi_sum_us = nsamp * theory_spi_one;
    *theory_pwm_period_us = (sample_rate > 0) ? (1000000u / sample_rate) : 0;
    *theory_fill_us = *theory_spi_sum_us;
}

/*
 * -H ping-pong buffer DMA channel proxies (DG1H / DG2 / DG3).
 * dma_a = handoff between buffer starts; dma_b/c = SPI fill window.
 */
static void dg_hw_buffer_dma_metrics(uint32_t fill_start_us, uint32_t ready_us,
                                     uint32_t *fill_us, uint32_t *handoff_us,
                                     uint32_t *dma_a_us, uint32_t *dma_b_us,
                                     uint32_t *dma_c_us)
{
    *fill_us = (ready_us >= fill_start_us && fill_start_us != 0) ?
        (ready_us - fill_start_us) : 0;
    *handoff_us = 0;
    if (dg_hw_last_usec_start != 0 && fill_start_us >= dg_hw_last_usec_start)
        *handoff_us = fill_start_us - dg_hw_last_usec_start;
    *dma_a_us = *handoff_us;
    *dma_b_us = *fill_us;
    *dma_c_us = *fill_us;
}

static uint32_t rpi_spi_theoretical_max_hz(void)
{
    return(spi_clock_hz / 2u);
}

static uint32_t clamp_spi_freq_hz(uint32_t hz)
{
    uint32_t spi_max = rpi_spi_theoretical_max_hz();

    if (hz < MIN_SPI_FREQ_HZ)
        return(MIN_SPI_FREQ_HZ);
    if (hz > spi_max)
        return(spi_max);
    return(hz);
}

static uint32_t pwm_duty_from_range(uint32_t range)
{
    uint32_t duty = (range + 1u) / 2u;

    if (duty < PWM_PACE_MIN_DUTY)
        duty = PWM_PACE_MIN_DUTY;
    if (duty > range)
        duty = range;
    return(duty);
}

static uint32_t pwm_paced_rate_hz(uint32_t freq_hz, uint32_t range)
{
    if (range == 0)
        return(0);
    return((freq_hz * 2u) / range);
}

/*
 * Choose the PWM clock and range for a target rate.  The range is rounded to
 * the nearest integer (the old code truncated, which could pace FASTER than the
 * request: 390625 Hz -> range 5 -> 400 kHz, shorter than one 32-clock SPI frame,
 * and the DMA chain stalled).
 */
static void pwm_plan(uint32_t rate, uint32_t *freq_out, uint32_t *range_out)
{
    uint32_t freq = pwm_freq_hz;
    uint32_t range;

    if (rate == 0)
        rate = 1;

    if (!pwm_freq_set)
    {
        while (freq < PWM_PACE_AUTO_MAX)
        {
            range = (freq * 2u) / rate;
            if (range >= PWM_PACE_TARGET_RANGE)
                break;
            freq *= 2u;
        }
    }

    range = (freq * 2u + rate / 2u) / rate;
    if (range < PWM_PACE_MIN_RANGE)
        range = PWM_PACE_MIN_RANGE;
    *freq_out = freq;
    *range_out = range;
}

/* Rate the PWM will really pace for 'rate', never above 'limit' (0 = no limit). */
static uint32_t pwm_quantize_rate(uint32_t rate, uint32_t limit)
{
    uint32_t freq, range;

    pwm_plan(rate, &freq, &range);
    while (limit > 0 && (freq * 2u) / range > limit)
        range++;
    return((freq * 2u) / range);
}

static void pwm_apply_sample_rate(uint32_t rate)
{
    uint32_t freq, range;

    pwm_plan(rate, &freq, &range);
    if (!pwm_freq_set)
        pwm_freq_hz = freq;
    pwm_range = range;
}

/*
 * Safe maximum dual-sample rate for an SPI clock: one sample needs 32 SCLK
 * (32e9 / f_sclk ns) plus a DMA/PWM overhead allowance (-X, default 1000 ns).
 * Rounded down to a rate the PWM can actually pace.
 */
static uint32_t hw_compute_max_rate(uint32_t spi_hz)
{
    uint64_t period_ns;
    uint32_t raw;

    if (spi_hz == 0)
        return(1);
    period_ns = ((uint64_t)SPI_CLKS_PER_DUAL_SAMPLE * 1000000000ull) / spi_hz + hw_overhead_ns;
    raw = (uint32_t)(1000000000ull / period_ns);
    return(pwm_quantize_rate(raw, raw));
}

static void pwm_log_config(uint32_t rate)
{
    uint32_t duty = pwm_duty_from_range(pwm_range);
    uint32_t paced = pwm_paced_rate_hz(pwm_freq_hz, pwm_range);

    printf("PWM pace: f=%u Hz range=%u duty=%u  paced=%u Hz (target %u Hz)\n",
           pwm_freq_hz, pwm_range, duty, paced, rate);
    if (duty < 2u)
        fprintf(stderr,
                "Note: pwm_duty=%u is marginal for -H; try -Y 2000000 or lower -R\n",
                duty);
}

static uint32_t dg_err_pct(uint32_t actual, uint32_t theory)
{
    int32_t diff;

    if (theory == 0)
        return(0);
    diff = (int32_t)actual - (int32_t)theory;
    if (diff < 0)
        diff = -diff;
    return((uint32_t)((uint64_t)diff * 100ull / theory));
}

static void dg_time_unpack_volt_sample(uint32_t raw32, uint16_t *adc1, uint16_t *adc2,
                                       uint32_t *unpack_us, uint32_t *volt_us,
                                       uint32_t *v1_x1000, uint32_t *v2_x1000)
{
    uint32_t t0, t1, t2;
    double v1, v2;

    t0 = dg_usec_now();
    *adc1 = ADC1_RAW_VAL(raw32);
    *adc2 = ADC2_RAW_VAL(raw32);
    t1 = dg_usec_now();
    v1 = ADC_VOLTAGE(*adc1);
    v2 = ADC_VOLTAGE(*adc2);
    t2 = dg_usec_now();
    *unpack_us = t1 - t0;
    *volt_us = t2 - t1;
    *v1_x1000 = (uint32_t)(v1 * 1000.0 + 0.5);
    *v2_x1000 = (uint32_t)(v2 * 1000.0 + 0.5);
}

static void dg_time_unpack_volt_batch(const uint32_t *samples, uint32_t nsamp,
                                      uint32_t *unpack_us, uint32_t *volt_us)
{
    uint32_t t0, t1, t2, i;
    volatile double vsum = 0.0;

    t0 = dg_usec_now();
    for (i = 0; i < nsamp; i++)
    {
        uint16_t a1 = ADC1_RAW_VAL(samples[i]);
        uint16_t a2 = ADC2_RAW_VAL(samples[i]);
        (void)a1;
        (void)a2;
    }
    t1 = dg_usec_now();
    for (i = 0; i < nsamp; i++)
    {
        vsum += ADC_VOLTAGE(ADC1_RAW_VAL(samples[i]));
        vsum += ADC_VOLTAGE(ADC2_RAW_VAL(samples[i]));
    }
    t2 = dg_usec_now();
    *unpack_us = t1 - t0;
    *volt_us = t2 - t1;
    (void)vsum;
}

static void dg_mode1_write_headers(FILE *fp)
{
    if (gather_csv_header_done[1])
        return;
    fprintf(fp, "# DG1 per-sample rows (-W/-D/-P/-H). capture_mode: 0=single 1=paced 2=pwm_hybrid 3=hw_dma\n");
    fprintf(fp, "# -H: actual_spi_us = amortized fill_us/N (cap theory_spi); see DG1H fill_start_us\n");
    fprintf(fp, "# actual_period_us uses wall time between iteration starts (CSV deferred after capture).\n");
    fprintf(fp, "# measured_batch_fps_x1000: actual UI frames/s * 1000 for this batch (1 frame = N samples).\n");
    fprintf(fp,
            "record_type,batch_seq,capture_mode,sample_idx,"
            "requested_rate_hz,applied_rate_hz,measured_batch_fps_x1000,"
            "actual_rate_from_period_hz,theory_rate_hz,rate_err_pct,"
            "actual_spi_us,theory_spi_us,spi_err_pct,"
            "actual_pack_us,theory_pack_us,"
            "actual_pace_us,theory_pace_us,pace_err_pct,"
            "actual_period_us,theory_period_us,period_err_pct,"
            "actual_proc_us,theory_proc_us,"
            "dma_a_us,dma_b_us,dma_c_us,unpack_us,volt_us,"
            "adc1_raw,adc2_raw,adc1_v_x1000,adc2_v_x1000\n");
    gather_csv_header_done[1] = 1;
}

static void dg_mode1h_write_headers(FILE *fp)
{
    if (gather_dg1h_header_done)
        return;
    fprintf(fp, "# DG1H hardware DMA (-H) buffer ping-pong; fill_start from DMA USEC CB\n");
    fprintf(fp, "# measured_batch_fps_x1000: actual UI frames/s * 1000 (inter-buffer wall time).\n");
    fprintf(fp,
            "record_type,batch_seq,capture_mode,buffer_idx,buf_event_seq,"
            "sample_count,requested_rate_hz,applied_rate_hz,actual_achieved_rate_hz,"
            "measured_batch_fps_x1000,"
            "fill_start_us,ready_us,local_latency_us,"
            "actual_fill_us,theory_fill_us,fill_err_pct,"
            "actual_handoff_us,theory_pwm_period_us,"
            "actual_dma_batch_us,theory_spi_sum_us,dma_batch_err_pct,"
            "actual_capture_us,theory_capture_us,capture_err_pct,"
            "dma_a_us,dma_b_us,dma_c_us,proc_us,unpack_us,volt_us,overrun_flag,"
            "adc1_raw_0,adc2_raw_0,adc1_v_x1000_0,adc2_v_x1000_0\n");
    gather_dg1h_header_done = 1;
}
/*
 * DG1: per-sample row for polled / -D / -P paths.
 * dma_a_us = PWM pace wait (-P); dma_b_us/dma_c_us = 0 (SPI not on DMA B/C).
 */
static void dg_emit_mode1_sample(uint32_t batch_seq, uint32_t capture_mode,
                                 uint32_t sample_idx, uint32_t spi_us, uint32_t pack_us,
                                 uint32_t pace_us, uint32_t period_wall_us, uint32_t raw32)
{
    FILE *fp;
    uint32_t period_us = (period_wall_us > 0) ? period_wall_us : (spi_us + pack_us + pace_us);
    uint32_t actual_pace_us = pace_us;
    uint32_t theory_spi, theory_period, theory_pace, theory_proc = 0;
    uint32_t theory_pack = 0, theory_rate = sample_rate;
    uint32_t actual_rate = (period_us > 0) ? (1000000u / period_us) : 0;
    uint32_t rate_err_pct, spi_err_pct, pace_err_pct, period_err_pct;
    uint32_t dma_a_us = 0, dma_b_us = 0, dma_c_us = 0, proc_us = pack_us;
    uint32_t unpack_us = 0, volt_us = 0, v1_x1000 = 0, v2_x1000 = 0;
    uint16_t adc1, adc2;

    if (gather_mode != 1)
        return;

    if (period_wall_us > 0 && period_wall_us > spi_us + pack_us)
        actual_pace_us = period_wall_us - spi_us - pack_us;

    if (capture_mode == DG_CAP_PWM_HYBRID)
        dma_a_us = actual_pace_us;

    dg_theory_sample(&theory_spi, &theory_period, &theory_pace);
    dg_time_unpack_volt_sample(raw32, &adc1, &adc2, &unpack_us, &volt_us,
                               &v1_x1000, &v2_x1000);

    rate_err_pct = dg_err_pct(actual_rate, theory_rate);
    spi_err_pct = dg_err_pct(spi_us, theory_spi);
    pace_err_pct = dg_err_pct(actual_pace_us, theory_pace);
    period_err_pct = dg_err_pct(period_us, theory_period);

    dg_open_log();
    fp = dg_output();
    dg_mode1_write_headers(fp);
    fprintf(fp,
            "DG1,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            batch_seq, capture_mode, sample_idx,
            ws_requested_rate, sample_rate, dg_emit_batch_fps_x1000,
            actual_rate, theory_rate, rate_err_pct,
            spi_us, theory_spi, spi_err_pct,
            pack_us, theory_pack,
            actual_pace_us, theory_pace, pace_err_pct,
            period_us, theory_period, period_err_pct,
            proc_us, theory_proc,
            dma_a_us, dma_b_us, dma_c_us, unpack_us, volt_us,
            adc1, adc2, v1_x1000, v2_x1000);
    fflush(fp);
}

/*
 * DG1H: per-buffer row for -H hardware DMA (ping-pong rxd1/rxd2).
 * dma_a_us ~ handoff (PWM pacing between buffer starts);
 * dma_b_us/dma_c_us ~ fill_us (combined SPI RX/TX DMA transfer window).
 */
static void dg_emit_mode1_hw_buffer(uint32_t batch_seq, uint32_t buffer_idx,
                                    uint32_t usec_start, uint32_t ready_us,
                                    uint32_t dma_batch_us, uint32_t proc_us,
                                    uint32_t nsamp, uint32_t achieved_rate,
                                    int overrun_flag, const uint32_t *samples)
{
    FILE *fp;
    uint32_t fill_us, handoff_us = 0, local_latency_us = 0;
    uint32_t dma_a_us, dma_b_us, dma_c_us;
    uint32_t unpack_us = 0, volt_us = 0;
    uint32_t theory_capture, theory_spi_sum, theory_pwm_period, theory_fill;
    uint32_t fill_err_pct = 0, dma_batch_err_pct = 0, capture_err_pct = 0;
    uint32_t measured_batch_fps_x1000 = dg_measure_batch_fps_from_rate(achieved_rate, nsamp);
    uint16_t adc1_0, adc2_0;
    uint32_t v1_x1000, v2_x1000;

    if (gather_mode != 1 || !samples || nsamp == 0)
        return;

    dg_hw_buffer_dma_metrics(usec_start, ready_us, &fill_us, &handoff_us,
                             &dma_a_us, &dma_b_us, &dma_c_us);
    local_latency_us = fill_us;

    dg_theory_buffer(nsamp, &theory_capture, &theory_spi_sum, &theory_pwm_period,
                     &theory_fill);
    fill_err_pct = dg_err_pct(fill_us, theory_fill);
    dma_batch_err_pct = dg_err_pct(dma_batch_us, theory_spi_sum);
    capture_err_pct = dg_err_pct(dma_batch_us, theory_capture);

    dg_time_unpack_volt_batch(samples, nsamp, &unpack_us, &volt_us);
    adc1_0 = ADC1_RAW_VAL(samples[0]);
    adc2_0 = ADC2_RAW_VAL(samples[0]);
    v1_x1000 = (uint32_t)(ADC_VOLTAGE(adc1_0) * 1000.0 + 0.5);
    v2_x1000 = (uint32_t)(ADC_VOLTAGE(adc2_0) * 1000.0 + 0.5);

    dg_hw_buf_event_seq++;
    dg_hw_last_usec_start = usec_start;
    dg_hw_last_ready_us = ready_us;

    dg_open_log();
    fp = dg_output();
    dg_mode1h_write_headers(fp);
    fprintf(fp,
            "DG1H,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            batch_seq, DG_CAP_HW_DMA, buffer_idx, dg_hw_buf_event_seq,
            nsamp, ws_requested_rate, sample_rate, achieved_rate,
            measured_batch_fps_x1000,
            usec_start, ready_us, local_latency_us,
            fill_us, theory_fill, fill_err_pct,
            handoff_us, theory_pwm_period,
            dma_batch_us, theory_spi_sum, dma_batch_err_pct,
            dma_batch_us, theory_capture, capture_err_pct,
            dma_a_us, dma_b_us, dma_c_us, proc_us, unpack_us, volt_us,
            (uint32_t)overrun_flag,
            (uint32_t)adc1_0, (uint32_t)adc2_0, v1_x1000, v2_x1000);
    fflush(fp);
}

/*
 * DG1 per-sample rows for -H: amortized SPI time from bulk DMA fill window.
 * sample i uses theory_period for scheduled pacing (same as DG4H sample_sched_us).
 */
static void dg_emit_mode1_hw_flush(uint32_t batch_seq, uint32_t nsamp,
                                   uint32_t fill_start_us, uint32_t fill_us,
                                   uint32_t batch_us, const uint32_t *samples)
{
    uint32_t i, theory_spi, theory_period, theory_pace;
    uint32_t amort_spi;

    if (gather_mode != 1 || !hw_dma || !samples || nsamp == 0)
        return;

    dg_emit_batch_fps_x1000 = dg_measure_batch_fps_x1000(batch_us);

    dg_theory_sample(&theory_spi, &theory_period, &theory_pace);
    amort_spi = theory_spi;
    if (fill_us > 0 && nsamp > 0)
    {
        amort_spi = fill_us / nsamp;
        if (amort_spi > theory_spi)
            amort_spi = theory_spi;
    }

    for (i = 0; i < nsamp; i++)
    {
        uint32_t period_wall = (i > 0) ? theory_period : 0;

        dg_emit_mode1_sample(batch_seq, DG_CAP_HW_DMA, i, amort_spi, 0, 0,
                             period_wall, samples[i]);
    }
}

static void dg_mode1_iter_mark(uint32_t idx)
{
    if (gather_mode == 1)
        dg1_iter_us[idx] = dg_usec_now();
}

static void dg_mode1_store(uint32_t idx, uint32_t spi_us, uint32_t pack_us,
                           uint32_t pace_us, uint16_t adc1, uint16_t adc2)
{
    dg1_spi_us[idx] = spi_us;
    dg1_pack_us[idx] = pack_us;
    dg1_pace_us[idx] = pace_us;
    dg1_adc1[idx] = adc1;
    dg1_adc2[idx] = adc2;
}

static void dg_emit_mode1_flush(uint32_t batch_seq, uint32_t capture_mode,
                                uint32_t nsamp, uint32_t batch_us)
{
    uint32_t i;

    if (gather_mode != 1 || nsamp == 0)
        return;

    dg_emit_batch_fps_x1000 = dg_measure_batch_fps_x1000(batch_us);

    for (i = 0; i < nsamp; i++)
    {
        uint32_t period_wall = (i > 0) ? (dg1_iter_us[i] - dg1_iter_us[i - 1]) : 0;
        uint32_t raw32 = ((uint32_t)(dg1_adc1[i] << 2) << 16) |
                         ((uint32_t)(dg1_adc2[i] << 2) & 0xFFFF);

        dg_emit_mode1_sample(batch_seq, capture_mode, i, dg1_spi_us[i], dg1_pack_us[i],
                             dg1_pace_us[i], period_wall, raw32);
    }

    dg_batch_seq = batch_seq;
}

static void dg_mode4_write_headers(FILE *fp)
{
    if (gather_csv_header_done[4])
        return;
    fprintf(fp, "# DG4 PWM hybrid (-P): DMA channel A pace ping-pong + polled SPI per sample\n");
    fprintf(fp, "# DMA A: 4-CB loop (PWM FIF1 -> pace_flag mem-write -> PWM -> mem-write)\n");
    fprintf(fp, "# DMA B/C unused; samples packed into rxd1[i] after polled adc_get_dual_sample()\n");
    fprintf(fp, "# Equations: docs/dg_gather_equations.md section 5 (DG4)\n");
    fprintf(fp, "# measured_batch_fps_x1000: actual UI frames/s * 1000 for this batch (1 frame = N samples).\n");
    fprintf(fp,
            "record_type,batch_seq,sample_idx,"
            "requested_rate_hz,applied_rate_hz,measured_batch_fps_x1000,"
            "actual_rate_from_period_hz,theory_rate_hz,rate_err_pct,"
            "actual_spi_us,theory_spi_us,spi_err_pct,"
            "actual_pack_us,theory_pack_us,"
            "actual_pace_us,theory_pace_us,pace_err_pct,"
            "actual_period_us,theory_period_us,period_err_pct,"
            "actual_dma_a_us,theory_dma_a_us,dma_a_err_pct,"
            "actual_dma_b_us,theory_dma_b_us,dma_b_err_pct,"
            "actual_dma_c_us,theory_dma_c_us,dma_c_err_pct,"
            "actual_pingpong_us,theory_pingpong_us,pingpong_err_pct,"
            "pace_flag,unpack_us,volt_us,"
            "adc1_raw,adc2_raw,adc1_v_x1000,adc2_v_x1000\n");
    gather_csv_header_done[4] = 1;
}

/*
 * DG4: per-sample row for -P PWM hybrid (DMA-A hardware pace + polled SPI).
 * dma_a_us = CPU wait for pace_flag toggle (DMA A mem-write from CB ping-pong).
 * pingpong_us = wall time between iteration starts (full sample period).
 * dma_b_us / dma_c_us = 0 (SPI is polled, not SPI-DMA on -P).
 */
static void dg_emit_mode4_sample(uint32_t batch_seq, uint32_t sample_idx,
                                 uint32_t spi_us, uint32_t pack_us, uint32_t pace_us,
                                 uint32_t pace_flag, uint32_t period_wall_us,
                                 uint32_t raw32)
{
    FILE *fp;
    uint32_t period_us = (period_wall_us > 0) ? period_wall_us : (spi_us + pack_us + pace_us);
    uint32_t actual_pace_us = pace_us;
    uint32_t pingpong_us = period_wall_us;
    uint32_t theory_spi, theory_period, theory_pace, theory_rate = sample_rate;
    uint32_t theory_pack = 0, theory_dma_b = 0, theory_dma_c = 0;
    uint32_t actual_rate = (period_us > 0) ? (1000000u / period_us) : 0;
    uint32_t rate_err_pct, spi_err_pct, pace_err_pct, period_err_pct;
    uint32_t dma_a_err_pct, dma_b_err_pct, dma_c_err_pct, pingpong_err_pct;
    uint32_t dma_a_us, dma_b_us = 0, dma_c_us = 0;
    uint32_t theory_dma_a, theory_pingpong;
    uint32_t unpack_us = 0, volt_us = 0, v1_x1000 = 0, v2_x1000 = 0;
    uint16_t adc1, adc2;

    if (gather_mode != 4)
        return;

    if (period_wall_us > 0 && period_wall_us > spi_us + pack_us)
        actual_pace_us = period_wall_us - spi_us - pack_us;

    dma_a_us = actual_pace_us;

    dg_theory_sample(&theory_spi, &theory_period, &theory_pace);
    theory_dma_a = theory_pace;
    theory_pingpong = theory_period;

    rate_err_pct = dg_err_pct(actual_rate, theory_rate);
    spi_err_pct = dg_err_pct(spi_us, theory_spi);
    pace_err_pct = dg_err_pct(actual_pace_us, theory_pace);
    period_err_pct = dg_err_pct(period_us, theory_period);
    dma_a_err_pct = dg_err_pct(dma_a_us, theory_dma_a);
    dma_b_err_pct = dg_err_pct(dma_b_us, theory_dma_b);
    dma_c_err_pct = dg_err_pct(dma_c_us, theory_dma_c);
    pingpong_err_pct = dg_err_pct(pingpong_us, theory_pingpong);

    dg_time_unpack_volt_sample(raw32, &adc1, &adc2, &unpack_us, &volt_us,
                               &v1_x1000, &v2_x1000);

    dg_open_log();
    fp = dg_output();
    dg_mode4_write_headers(fp);
    fprintf(fp,
            "DG4,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            batch_seq, sample_idx,
            ws_requested_rate, sample_rate, dg_emit_batch_fps_x1000,
            actual_rate, theory_rate, rate_err_pct,
            spi_us, theory_spi, spi_err_pct,
            pack_us, theory_pack,
            actual_pace_us, theory_pace, pace_err_pct,
            period_us, theory_period, period_err_pct,
            dma_a_us, theory_dma_a, dma_a_err_pct,
            dma_b_us, theory_dma_b, dma_b_err_pct,
            dma_c_us, theory_dma_c, dma_c_err_pct,
            pingpong_us, theory_pingpong, pingpong_err_pct,
            pace_flag, unpack_us, volt_us,
            adc1, adc2, v1_x1000, v2_x1000);
    fflush(fp);
}

static void dg_mode4_iter_mark(uint32_t idx)
{
    if (gather_mode == 4)
        dg4_iter_us[idx] = dg_usec_now();
}

static void dg_mode4_store(uint32_t idx, uint32_t spi_us, uint32_t pack_us,
                           uint32_t pace_us, uint32_t pace_flag,
                           uint16_t adc1, uint16_t adc2)
{
    dg4_spi_us[idx] = spi_us;
    dg4_pack_us[idx] = pack_us;
    dg4_pace_us[idx] = pace_us;
    dg4_pace_flag[idx] = pace_flag;
    dg4_adc1[idx] = adc1;
    dg4_adc2[idx] = adc2;
}

static void dg_emit_mode4_flush(uint32_t batch_seq, uint32_t nsamp, uint32_t batch_us)
{
    uint32_t i;

    if (gather_mode != 4 || nsamp == 0)
        return;

    dg_emit_batch_fps_x1000 = dg_measure_batch_fps_x1000(batch_us);

    for (i = 0; i < nsamp; i++)
    {
        uint32_t period_wall = (i > 0) ? (dg4_iter_us[i] - dg4_iter_us[i - 1]) : 0;
        uint32_t raw32 = ((uint32_t)(dg4_adc1[i] << 2) << 16) |
                         ((uint32_t)(dg4_adc2[i] << 2) & 0xFFFF);

        dg_emit_mode4_sample(batch_seq, i, dg4_spi_us[i], dg4_pack_us[i],
                             dg4_pace_us[i], dg4_pace_flag[i], period_wall, raw32);
    }

    dg_batch_seq = batch_seq;
}

static void dg_mode4h_write_headers(FILE *fp)
{
    if (gather_dg4h_header_done)
        return;
    fprintf(fp, "# DG4H hardware DMA (-H): per-sample rows from ping-pong buffer after DMA USEC fill_start\n");
    fprintf(fp, "# actual_spi_us = nominal hw transfer (32 SCLK); amort_spi_us = fill_us/N when fill known\n");
    fprintf(fp, "# Equations: docs/dg_gather_equations.md section 5 (adapted for -H)\n");
    fprintf(fp, "# measured_batch_fps_x1000: actual UI frames/s * 1000 for this buffer batch.\n");
    fprintf(fp,
            "record_type,batch_seq,buffer_idx,sample_idx,fill_start_us,sample_sched_us,"
            "requested_rate_hz,applied_rate_hz,measured_batch_fps_x1000,"
            "actual_rate_from_period_hz,theory_rate_hz,rate_err_pct,"
            "actual_spi_us,theory_spi_us,spi_err_pct,amort_spi_us,"
            "actual_pack_us,theory_pack_us,"
            "actual_pace_us,theory_pace_us,pace_err_pct,"
            "actual_period_us,theory_period_us,period_err_pct,"
            "actual_dma_a_us,theory_dma_a_us,dma_a_err_pct,"
            "actual_dma_b_us,theory_dma_b_us,dma_b_err_pct,"
            "actual_dma_c_us,theory_dma_c_us,dma_c_err_pct,"
            "actual_pingpong_us,theory_pingpong_us,pingpong_err_pct,"
            "buffer_idx_flag,unpack_us,volt_us,"
            "adc1_raw,adc2_raw,adc1_v_x1000,adc2_v_x1000\n");
    gather_dg4h_header_done = 1;
}

static void dg_emit_mode4h_sample(uint32_t batch_seq, uint32_t buffer_idx,
                                  uint32_t sample_idx, uint32_t fill_start_us,
                                  uint32_t sample_sched_us, uint32_t amort_spi_us,
                                  uint32_t raw32)
{
    FILE *fp;
    uint32_t theory_spi, theory_period, theory_pace, theory_rate = sample_rate;
    uint32_t theory_pack = 0, theory_dma_b, theory_dma_c;
    uint32_t actual_spi, actual_pace, actual_period;
    uint32_t actual_rate, rate_err_pct, spi_err_pct, pace_err_pct, period_err_pct;
    uint32_t dma_a_err_pct, dma_b_err_pct, dma_c_err_pct, pingpong_err_pct;
    uint32_t dma_a_us, dma_b_us, dma_c_us;
    uint32_t theory_dma_a, theory_pingpong;
    uint32_t unpack_us = 0, volt_us = 0, v1_x1000 = 0, v2_x1000 = 0;
    uint16_t adc1, adc2;

    if (gather_mode != 4 || !hw_dma)
        return;

    dg_theory_sample(&theory_spi, &theory_period, &theory_pace);
    actual_spi = theory_spi;
    actual_pace = theory_pace;
    actual_period = theory_period;
    theory_dma_a = theory_pace;
    theory_dma_b = theory_spi;
    theory_dma_c = theory_spi;
    theory_pingpong = theory_period;
    dma_a_us = theory_pace;
    dma_b_us = theory_spi;
    dma_c_us = theory_spi;

    actual_rate = (actual_period > 0) ? (1000000u / actual_period) : 0;
    rate_err_pct = dg_err_pct(actual_rate, theory_rate);
    spi_err_pct = dg_err_pct(amort_spi_us, theory_spi);
    pace_err_pct = dg_err_pct(actual_pace, theory_pace);
    period_err_pct = dg_err_pct(actual_period, theory_period);
    dma_a_err_pct = dg_err_pct(dma_a_us, theory_dma_a);
    dma_b_err_pct = dg_err_pct(dma_b_us, theory_dma_b);
    dma_c_err_pct = dg_err_pct(dma_c_us, theory_dma_c);
    pingpong_err_pct = dg_err_pct(actual_period, theory_pingpong);

    dg_time_unpack_volt_sample(raw32, &adc1, &adc2, &unpack_us, &volt_us,
                               &v1_x1000, &v2_x1000);

    dg_open_log();
    fp = dg_output();
    dg_mode4h_write_headers(fp);
    fprintf(fp,
            "DG4H,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            batch_seq, buffer_idx, sample_idx, fill_start_us, sample_sched_us,
            ws_requested_rate, sample_rate, dg_emit_batch_fps_x1000,
            actual_rate, theory_rate, rate_err_pct,
            actual_spi, theory_spi, spi_err_pct, amort_spi_us,
            0u, theory_pack,
            actual_pace, theory_pace, pace_err_pct,
            actual_period, theory_period, period_err_pct,
            dma_a_us, theory_dma_a, dma_a_err_pct,
            dma_b_us, theory_dma_b, dma_b_err_pct,
            dma_c_us, theory_dma_c, dma_c_err_pct,
            actual_period, theory_pingpong, pingpong_err_pct,
            buffer_idx, unpack_us, volt_us,
            adc1, adc2, v1_x1000, v2_x1000);
    fflush(fp);
}

static void dg_emit_mode4h_flush(uint32_t batch_seq, uint32_t buffer_idx,
                                 uint32_t nsamp, uint32_t fill_start_us,
                                 uint32_t fill_us, uint32_t batch_us,
                                 const uint32_t *samples)
{
    uint32_t i, theory_spi, theory_period, theory_pace;
    uint32_t amort_spi = 0;

    if (gather_mode != 4 || !hw_dma || !samples || nsamp == 0)
        return;

    dg_emit_batch_fps_x1000 = dg_measure_batch_fps_x1000(batch_us);

    dg_theory_sample(&theory_spi, &theory_period, &theory_pace);
    if (fill_us > 0 && nsamp > 0)
    {
        amort_spi = fill_us / nsamp;
        if (amort_spi > theory_spi)
            amort_spi = theory_spi;
    }
    else
        amort_spi = theory_spi;

    for (i = 0; i < nsamp; i++)
    {
        uint32_t sched = fill_start_us + (uint32_t)((uint64_t)i * theory_period);

        dg_emit_mode4h_sample(batch_seq, buffer_idx, i, fill_start_us, sched,
                              amort_spi, samples[i]);
    }
}

/*
 * Emit -H gather rows for one completed DMA buffer (DG1H/DG1/DG4H).
 * `samples` must already be byte-swapped into rx_buff layout.
 */
static void hw_dma_emit_gather_capture(uint32_t batch_seq, uint32_t buffer_idx,
                                       uint32_t nsamp, uint32_t fill_start_us,
                                       uint32_t ready_us, uint32_t batch_us,
                                       uint32_t proc_us, int overrun_flag,
                                       const uint32_t *samples)
{
    uint32_t achieved_rate, fill_us;

    if (!samples || nsamp == 0 || !gather_mode)
        return;

    fill_us = (ready_us >= fill_start_us && fill_start_us != 0) ?
        (ready_us - fill_start_us) : 0;
    if (batch_us == 0 && sample_rate > 0)
        batch_us = (uint32_t)((uint64_t)nsamp * 1000000ull / sample_rate);
    achieved_rate = ws_measure_achieved_rate(nsamp, batch_us);

    if (gather_mode == 1)
    {
        dg_emit_mode1_hw_buffer(batch_seq, buffer_idx, fill_start_us, ready_us,
                                batch_us, proc_us, nsamp, achieved_rate,
                                overrun_flag, samples);
        dg_emit_mode1_hw_flush(batch_seq, nsamp, fill_start_us, fill_us, batch_us, samples);
    }
    if (gather_mode == 4 && hw_dma)
        dg_emit_mode4h_flush(batch_seq, buffer_idx, nsamp, fill_start_us,
                             fill_us, batch_us, samples);
    if (gather_mode == 1 || gather_mode == 4)
        dg_batch_seq = batch_seq;
}

static void dg_mode3_write_headers(FILE *fp)
{
    if (gather_csv_header_done[3])
        return;
    fprintf(fp, "# DG3 batch row from capture thread; DG3W from WebSocket send thread\n");
    fprintf(fp, "# -H: dma_a/b/c_us columns same proxies as DG1H (handoff / fill)\n");
    fprintf(fp, "# measured_batch_fps_x1000: capture-side UI frames/s * 1000 (1 batch = N samples).\n");
    fprintf(fp,
            "record_type,batch_seq,sample_count,requested_rate_hz,applied_rate_hz,"
            "achieved_rate_hz,measured_batch_fps_x1000,capture_us,process_us,publish_us,spi_sum_us,sleep_sum_us,"
            "pack_sum_us,spi_mean_us,spi_min_us,spi_max_us,theory_capture_us,"
            "theory_spi_sum_us,batch_err_pct,"
            "fill_start_us,ready_us,fill_us,handoff_us,"
            "dma_a_us,theory_dma_a_us,dma_a_err_pct,"
            "dma_b_us,theory_dma_b_us,dma_b_err_pct,"
            "dma_c_us,theory_dma_c_us,dma_c_err_pct,buffer_idx,"
            "overruns,frame_bytes,publish_seq,"
            "ws_send_us,ws_send_bytes,ws_send_seq,status_send_us,ring_drops,"
            "ring_lag,rtt_1e4_ms,queue_wait_us,set_to_status_us\n");
    fprintf(fp,
            "record_type,publish_seq,queue_wait_us,ws_send_us,set_to_status_us,"
            "client_decode_us,client_render_us,client_handler_us,client_metrics_seq,"
            "measured_ws_delivery_fps_x1000\n");
    gather_csv_header_done[3] = 1;
}

static void dg_ctrl_mark_status_pending(uint16_t opcode)
{
    dg_ctrl_recv_us = dg_usec_now();
    dg_ctrl_status_pending = 1;
    dg_ctrl_status_opcode = opcode;
}

static void dg_emit_mode2_or_3(uint32_t nsamp, uint32_t capture_us,
                               uint64_t spi_sum, uint64_t pack_sum, uint64_t sleep_sum,
                               uint32_t spi_min, uint32_t spi_max,
                               uint32_t process_us, uint32_t publish_us,
                               uint32_t frame_bytes, uint32_t publish_seq,
                               uint32_t achieved_rate,
                               uint32_t hw_fill_start_us, uint32_t hw_ready_us,
                               uint32_t hw_buffer_idx)
{
    FILE *fp;
    uint32_t theory_capture = (sample_rate > 0 && nsamp > 0) ?
        (uint32_t)((uint64_t)nsamp * 1000000ull / sample_rate) : 0;
    uint32_t theory_spi_one = (spi_freq_actual > 0) ?
        (uint32_t)((uint64_t)SPI_CLKS_PER_DUAL_SAMPLE * 1000000ull / spi_freq_actual) : 0;
    uint32_t theory_spi_sum = nsamp * theory_spi_one;
    uint32_t batch_err_pct = 0;
    uint32_t spi_mean = (nsamp > 0) ? (uint32_t)(spi_sum / nsamp) : 0;
    uint32_t ws_send_us, ws_send_bytes, ws_send_seq, status_send_us;
    uint32_t rtt_1e4_ms, ring_lag = 0;
    uint32_t fill_us = 0, handoff_us = 0;
    uint32_t dma_a_us = 0, dma_b_us = 0, dma_c_us = 0;
    uint32_t theory_dma_a = 0, theory_dma_b = 0, theory_dma_c = 0;
    uint32_t dma_a_err_pct = 0, dma_b_err_pct = 0, dma_c_err_pct = 0;
    uint32_t fill_start_out = 0, ready_out = 0, buffer_idx_out = 0;
    uint32_t measured_batch_fps_x1000 = dg_measure_batch_fps_x1000(capture_us);

    if (gather_mode < 2)
        return;

    if (spi_min == 0xFFFFFFFFu)
        spi_min = 0;

    if (hw_dma)
    {
        uint32_t theory_capture_buf, theory_pwm_period, theory_fill;

        fill_start_out = hw_fill_start_us;
        ready_out = hw_ready_us;
        buffer_idx_out = hw_buffer_idx;
        dg_hw_buffer_dma_metrics(hw_fill_start_us, hw_ready_us,
                                 &fill_us, &handoff_us,
                                 &dma_a_us, &dma_b_us, &dma_c_us);
        dg_theory_buffer(nsamp, &theory_capture_buf, &theory_spi_sum, &theory_pwm_period,
                         &theory_fill);
        (void)theory_capture_buf;
        theory_dma_a = theory_pwm_period;
        theory_dma_b = theory_fill;
        theory_dma_c = theory_fill;
        dma_a_err_pct = dg_err_pct(dma_a_us, theory_dma_a);
        dma_b_err_pct = dg_err_pct(dma_b_us, theory_dma_b);
        dma_c_err_pct = dg_err_pct(dma_c_us, theory_dma_c);
        if (hw_fill_start_us != 0)
            dg_hw_last_usec_start = hw_fill_start_us;
    }

    dg_batch_seq++;
    dg_open_log();
    fp = dg_output();

    if (theory_capture > 0)
    {
        int32_t diff = (int32_t)capture_us - (int32_t)theory_capture;
        if (diff < 0)
            diff = -diff;
        batch_err_pct = (uint32_t)((uint64_t)diff * 100ull / theory_capture);
    }

    pthread_mutex_lock(&ws_ctrl_mu);
    rtt_1e4_ms = ws_last_rtt_1e4_ms;
    pthread_mutex_unlock(&ws_ctrl_mu);

    ws_send_us = dg_ws_send_us;
    ws_send_bytes = dg_ws_send_bytes;
    ws_send_seq = dg_ws_send_seq;
    status_send_us = dg_status_send_us;

    pthread_mutex_lock(&ws_mu);
    if (ws_publish_seq > ws_send_seq)
        ring_lag = ws_publish_seq - ws_send_seq;
    pthread_mutex_unlock(&ws_mu);

    if (gather_mode == 2 && !gather_csv_header_done[2])
    {
        fprintf(fp, "# -H: dma_a/b/c_us columns same proxies as DG1H (handoff / fill)\n");
        fprintf(fp, "# measured_batch_fps_x1000: capture-side UI frames/s * 1000 (1 batch = N samples).\n");
        fprintf(fp,
            "record_type,batch_seq,sample_count,requested_rate_hz,applied_rate_hz,"
            "achieved_rate_hz,measured_batch_fps_x1000,capture_us,process_us,publish_us,spi_sum_us,sleep_sum_us,"
            "pack_sum_us,spi_mean_us,spi_min_us,spi_max_us,theory_capture_us,"
            "theory_spi_sum_us,batch_err_pct,"
            "fill_start_us,ready_us,fill_us,handoff_us,"
            "dma_a_us,theory_dma_a_us,dma_a_err_pct,"
            "dma_b_us,theory_dma_b_us,dma_b_err_pct,"
            "dma_c_us,theory_dma_c_us,dma_c_err_pct,buffer_idx,"
            "overruns\n");
        gather_csv_header_done[2] = 1;
    }
    if (gather_mode == 3)
        dg_mode3_write_headers(fp);

    if (gather_mode == 2)
    {
        fprintf(fp,
            "DG2,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,"
            "%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            dg_batch_seq, nsamp, ws_requested_rate, sample_rate, achieved_rate,
            measured_batch_fps_x1000,
            capture_us, process_us, publish_us,
            (unsigned long long)spi_sum, (unsigned long long)sleep_sum,
            (unsigned long long)pack_sum,
            spi_mean, spi_min, spi_max, theory_capture, theory_spi_sum,
            batch_err_pct,
            fill_start_out, ready_out, fill_us, handoff_us,
            dma_a_us, theory_dma_a, dma_a_err_pct,
            dma_b_us, theory_dma_b, dma_b_err_pct,
            dma_c_us, theory_dma_c, dma_c_err_pct, buffer_idx_out,
            overrun_total);
    }
    else if (gather_mode == 3)
    {
        uint32_t queue_wait_us = dg_last_queue_wait_us;
        uint32_t set_lat = dg_set_to_status_us;

        fprintf(fp,
            "DG3,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,"
            "%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,"
            "%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            dg_batch_seq, nsamp, ws_requested_rate, sample_rate, achieved_rate,
            measured_batch_fps_x1000,
            capture_us, process_us, publish_us,
            (unsigned long long)spi_sum, (unsigned long long)sleep_sum,
            (unsigned long long)pack_sum,
            spi_mean, spi_min, spi_max, theory_capture, theory_spi_sum,
            batch_err_pct,
            fill_start_out, ready_out, fill_us, handoff_us,
            dma_a_us, theory_dma_a, dma_a_err_pct,
            dma_b_us, theory_dma_b, dma_b_err_pct,
            dma_c_us, theory_dma_c, dma_c_err_pct, buffer_idx_out,
            overrun_total,
            frame_bytes, publish_seq, ws_send_us, ws_send_bytes, ws_send_seq,
            status_send_us, ws_drop_total, ring_lag, rtt_1e4_ms,
            queue_wait_us, set_lat);
    }
    fflush(fp);
}

/*
 * DG3W: WebSocket send-completion row (WS thread, gather mode 3).
 * queue_wait_us = publish_done -> lws_write start; ties to publish_seq.
 */
static void dg_emit_ws_send_metrics(uint32_t seq, uint32_t queue_wait_us, uint32_t send_us)
{
    FILE *fp;
    uint32_t set_lat, client_dec, client_ren, client_seq, client_hdl;
    uint32_t now_us, ws_delivery_fps_x1000 = 0;

    if (gather_mode != 3)
        return;

    now_us = dg_usec_now();
    if (dg_last_ws_send_complete_us != 0 && now_us > dg_last_ws_send_complete_us)
        ws_delivery_fps_x1000 = (uint32_t)(1000000000ull /
            (now_us - dg_last_ws_send_complete_us));
    dg_last_ws_send_complete_us = now_us;

    set_lat = dg_set_to_status_us;
    client_dec = dg_client_decode_us;
    client_ren = dg_client_render_us;
    client_seq = dg_client_metrics_seq;
    client_hdl = dg_client_handler_us;

    if (client_seq != seq)
        client_dec = client_ren = client_hdl = 0;

    dg_open_log();
    fp = dg_output();
    dg_mode3_write_headers(fp);
    fprintf(fp, "DG3W,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
            seq, queue_wait_us, send_us, set_lat,
            client_dec, client_ren, client_hdl, client_seq,
            ws_delivery_fps_x1000);
    fflush(fp);
}

static void bin12(uint16_t v, char out[13])
{
    for (int i = 11; i >= 0; i--)
        out[11 - i] = (v & (1u << i)) ? '1' : '0';
    out[12] = '\0';
}

static void ws_print_batch(const uint32_t *samples, const uint32_t *exec_times,
                           uint32_t count, uint32_t t0_us, uint32_t rate, uint32_t base_sample)
{
    uint32_t rtt_1e4_ms;
    uint32_t rtt_ms_whole;
    uint32_t rtt_ms_frac;
    struct timespec batch_ts;

    clock_gettime(CLOCK_REALTIME, &batch_ts);
    pthread_mutex_lock(&ws_ctrl_mu);
    rtt_1e4_ms = ws_last_rtt_1e4_ms;
    pthread_mutex_unlock(&ws_ctrl_mu);
    rtt_ms_whole = rtt_1e4_ms / 10000u;
    rtt_ms_frac = rtt_1e4_ms % 10000u;

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t raw = samples[i];
        uint16_t adc1_raw = ADC1_RAW_VAL(raw);
        uint16_t adc2_raw = ADC2_RAW_VAL(raw);
        char adc1_bin[13], adc2_bin[13];
        uint32_t exec_time = t0_us;
        uint32_t sample_num = base_sample + i;
        uint32_t buff_used = (sample_num + 1) * SAMP_SIZE;
        uint32_t offset_us = 0;
        char ts[64];

        if (exec_times)
            exec_time = exec_times[i];
        else if (rate > 0)
            exec_time = t0_us + (i * 1000000 / rate);

        if (rate > 0)
            offset_us = (i * 1000000 / rate);

        {
            struct timespec sample_ts = batch_ts;
            sample_ts.tv_nsec += (long)offset_us * 1000;
            if (sample_ts.tv_nsec >= 1000000000L)
            {
                sample_ts.tv_sec += sample_ts.tv_nsec / 1000000000L;
                sample_ts.tv_nsec = sample_ts.tv_nsec % 1000000000L;
            }
            format_timestamp(ts, sizeof(ts));
        }

        bin12(adc1_raw, adc1_bin);
        bin12(adc2_raw, adc2_bin);

        printf("%s,%u,%u,%s,%.9f,%u,%s,%.9f,%u,%u,%u.%04u\n",
            ts,
            sample_num,
            adc1_raw, adc1_bin, ADC_VOLTAGE(adc1_raw),
            adc2_raw, adc2_bin, ADC_VOLTAGE(adc2_raw),
            exec_time, buff_used, rtt_ms_whole, rtt_ms_frac);
    }
    fflush(stdout);
}

static uint32_t ws_clamp_applied_rate(uint32_t rate)
{
    if (rate > hw_max_sample_rate)
        rate = hw_max_sample_rate;
    /* Report the rate the PWM really paces (not the raw request). */
    return(pwm_quantize_rate(rate, hw_max_sample_rate));
}

static uint32_t ws_measure_achieved_rate(uint32_t nsamp, uint32_t batch_us)
{
    if (batch_us == 0 || nsamp == 0)
        return(0);
    return((uint32_t)((uint64_t)nsamp * 1000000ull / batch_us));
}

/* One UI frame = one batch of N samples; fps stored as integer * 1000 (e.g. 15625 = 15.625 fps). */
static uint32_t dg_measure_batch_fps_x1000(uint32_t batch_us)
{
    if (batch_us == 0)
        return(0);
    return((uint32_t)(1000000000ull / batch_us));
}

static uint32_t dg_measure_batch_fps_from_rate(uint32_t achieved_rate_hz, uint32_t nsamp)
{
    if (achieved_rate_hz == 0 || nsamp == 0)
        return(0);
    return((uint32_t)((uint64_t)achieved_rate_hz * 1000ull / nsamp));
}

static void ws_apply_settings_now(uint32_t rate, uint32_t count, uint32_t flags, int from_client)
{
    int rate_changed = 0, count_changed = 0, mode_changed = 0;
    uint32_t mode_flags = flags & (WS_CTRL_FLAG_CONTINUOUS | WS_CTRL_FLAG_DMA |
                                   WS_CTRL_FLAG_SINGLE | WS_CTRL_FLAG_PWM_HYBRID);

    /*
     * STATUS ping only: WANT_ACK with no rate/count/mode — reply STATUS, do not
     * restart capture.  Do NOT treat SET rate+count with WANT_ACK (flags=0x8) as
     * ping-only; LABSoft often sends requested rate with only WANT_ACK set.
     */
    if (rate == 0 && count == 0 && !mode_flags && flags == WS_CTRL_FLAG_WANT_ACK)
        return;

    if (rate > 0)
    {
        if (from_client && rate_locked)
        {
            ws_requested_rate = rate;
            if (verbose)
                fprintf(stderr,
                        "SET rate %u ignored (CLI -R %u locked; no client override)\n",
                        rate, cli_sample_rate);
        }
        else
        {
            uint32_t applied = ws_clamp_applied_rate(rate);

            ws_requested_rate = rate;
            if (applied != sample_rate)
                rate_changed = 1;
            sample_rate = applied;
            ws_next_sample_rate = applied;
            if (rate != applied)
            {
                /* The WebClient re-sends its SET with every ping, so log each (request, applied)
                 * pair only once instead of on every ping. */
                static uint32_t logged_req, logged_applied;

                if (rate != logged_req || applied != logged_applied)
                {
                    logged_req = rate;
                    logged_applied = applied;
                    if (rate > hw_max_sample_rate)
                        fprintf(stderr,
                                "SET rate %u clamped to hardware max %u Hz (-K for higher SPI)\n",
                                rate, applied);
                    else
                        fprintf(stderr,
                                "SET rate %u -> %u Hz (nearest rate the PWM pacing can produce)\n",
                                rate, applied);
                }
            }
            else if (verbose)
                fprintf(stderr, "SET rate %u applied (matches request)\n", applied);
        }
    }
    if (count > 0)
    {
        if (count != sample_count)
            count_changed = 1;
        sample_count = count;
        ws_next_sample_count = count;
    }

    if (mode_flags)
    {
        ws_next_flags = flags;
        if (flags & WS_CTRL_FLAG_CONTINUOUS)
            continuous = 1;
        if (flags & WS_CTRL_FLAG_SINGLE)
        {
            ws_next_single = 1;
            ws_next_pwm_hybrid = 0;
            ws_mode_pending = 1;
            mode_changed = 1;
        }
        else if (flags & WS_CTRL_FLAG_DMA)
        {
            ws_next_single = 0;
            ws_next_pwm_hybrid = 0;
            ws_mode_pending = 1;
            mode_changed = 1;
        }
        else if (flags & WS_CTRL_FLAG_PWM_HYBRID)
        {
            ws_next_single = 0;
            ws_next_pwm_hybrid = 1;
            ws_mode_pending = 1;
            mode_changed = 1;
        }
    }

    if (sample_rate > 0 && (rate_changed || count_changed))
        pwm_apply_sample_rate(sample_rate);

    if (rate_changed || count_changed || mode_changed)
        ws_ctrl_pending = 1;
}

static void ws_request_settings(uint32_t rate, uint32_t count, uint32_t flags, int from_client)
{
    if (count > MAX_SAMPS)
        count = MAX_SAMPS;

    if (verbose || (flags & ~WS_CTRL_FLAG_WANT_ACK))
        fprintf(stderr, "ADCC SET rate=%u count=%u flags=0x%x%s\n",
                rate, count, flags, from_client ? "" : " (CLI)");
    pthread_mutex_lock(&ws_ctrl_mu);
    ws_apply_settings_now(rate, count, flags, from_client);
    pthread_mutex_unlock(&ws_ctrl_mu);
}

static void ws_set_streaming(int on)
{
    pthread_mutex_lock(&ws_ctrl_mu);
    ws_streaming = on ? 1 : 0;
    pthread_mutex_unlock(&ws_ctrl_mu);
}

/* Pi link throughput from /sys/class/net (usb0 RNDIS gadget, eth0, wlan0). */
static char net_iface[16];
static uint64_t net_last_rx;
static uint64_t net_last_tx;
static uint64_t net_last_us;
static uint32_t net_tx_bps;
static uint32_t net_rx_bps;

static int net_read_iface_bytes(const char *iface, uint64_t *rx, uint64_t *tx)
{
    char path[96];
    FILE *fp;
    unsigned long long v;

    snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/rx_bytes", iface);
    fp = fopen(path, "r");
    if (!fp)
        return -1;
    if (fscanf(fp, "%llu", &v) != 1)
    {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    *rx = (uint64_t)v;

    snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_bytes", iface);
    fp = fopen(path, "r");
    if (!fp)
        return -1;
    if (fscanf(fp, "%llu", &v) != 1)
    {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    *tx = (uint64_t)v;
    return 0;
}

static void net_pick_iface(void)
{
    static const char *candidates[] = { "usb0", "eth0", "wlan0", NULL };
    int i;
    uint64_t rx, tx;

    if (net_iface[0])
        return;
    for (i = 0; candidates[i]; i++)
    {
        if (net_read_iface_bytes(candidates[i], &rx, &tx) == 0)
        {
            strncpy(net_iface, candidates[i], sizeof(net_iface) - 1);
            net_iface[sizeof(net_iface) - 1] = '\0';
            net_last_rx = rx;
            net_last_tx = tx;
            net_last_us = dg_usec_now();
            return;
        }
    }
}

static void net_update_rates(void)
{
    uint64_t rx, tx, now_us, dt_us;

    net_pick_iface();
    if (!net_iface[0])
    {
        net_tx_bps = 0;
        net_rx_bps = 0;
        return;
    }
    if (net_read_iface_bytes(net_iface, &rx, &tx) != 0)
        return;

    now_us = dg_usec_now();
    if (net_last_us && now_us > net_last_us)
    {
        dt_us = now_us - net_last_us;
        if (dt_us >= 100000u)
        {
            if (tx >= net_last_tx)
                net_tx_bps = (uint32_t)((tx - net_last_tx) * 1000000ull / dt_us);
            if (rx >= net_last_rx)
                net_rx_bps = (uint32_t)((rx - net_last_rx) * 1000000ull / dt_us);
            net_last_tx = tx;
            net_last_rx = rx;
            net_last_us = now_us;
        }
    }
}

static void ws_fill_status(WS_STATUS_FRAME *st)
{
    uint32_t flags = 0;

    memset(st, 0, sizeof(*st));
    st->base.magic = htonl(WS_CTRL_MAGIC);
    st->base.version = htons(WS_CTRL_VERSION);
    st->base.opcode = htons(WS_CTRL_STATUS);
    st->base.sample_rate = htonl((uint32_t)sample_rate);
    st->base.sample_count = htonl((uint32_t)sample_count);
    if (continuous)
        flags |= WS_CTRL_FLAG_CONTINUOUS;
    if (ws_single)
        flags |= WS_STATUS_FLAG_SINGLE;
    else if (ws_pwm_hybrid)
        flags |= WS_STATUS_FLAG_PWM_HYBRID;
    else
        flags |= WS_STATUS_FLAG_DMA;
    st->base.flags = htonl(flags);

    pthread_mutex_lock(&ws_mu);
    st->seq = htonl(ws_publish_seq);
    st->drops = htonl(ws_drop_total);
    pthread_mutex_unlock(&ws_mu);
    st->overruns = htonl(overrun_total);
    st->vref_mv = htonl(WS_VREF_MV);
    st->max_rate = htonl(hw_max_sample_rate);
    st->max_samps = htonl(MAX_SAMPS);
    st->features = htonl(WS_FEAT_TRAILER | WS_FEAT_RING | WS_FEAT_STATUS |
                         WS_FEAT_SINGLE_DEFAULT | WS_FEAT_PWM_HYBRID | WS_FEAT_METRICS |
                         WS_FEAT_RATE_DETAIL | WS_FEAT_RNDIS);
    st->requested_rate = htonl(ws_requested_rate);
    st->achieved_rate = htonl(ws_achieved_rate);
    net_update_rates();
    st->rndis_tx_bps = htonl(net_tx_bps);
    st->rndis_rx_bps = htonl(net_rx_bps);

    if (verbose)
        fprintf(stderr,
                "STATUS requestedRate=%u appliedRate=%u achievedRate=%u "
                "appliedCount=%u maxRate=%u drops=%u overruns=%u "
                "rndisTx=%u rndisRx=%u bps (%s)\n",
                ws_requested_rate, sample_rate, ws_achieved_rate,
                sample_count, hw_max_sample_rate,
                ws_drop_total, overrun_total,
                net_tx_bps, net_rx_bps,
                net_iface[0] ? net_iface : "none");
}

static int ws_ring_find(uint32_t seq, const WS_RING_SLOT **out)
{
    uint32_t i;

    for (i = 0; i < WS_RING_SLOTS; i++)
    {
        if (ws_ring[i].seq == seq && ws_ring[i].len > 0)
        {
            *out = &ws_ring[i];
            return 1;
        }
    }
    return 0;
}

static void ws_handle_control_frame(struct lws *wsi, WS_CLIENT_STATE *ps,
                                    const uint8_t *data, size_t len)
{
    WS_CTRL_FRAME f;
    uint32_t magic, rate, count, flags;
    uint16_t version, opcode;

    if (len < sizeof(f))
        return;
    memcpy(&f, data, sizeof(f));
    magic = ntohl(f.magic);
    if (magic != WS_CTRL_MAGIC)
        return;
    version = ntohs(f.version);
    if (version != WS_CTRL_VERSION)
        return;
    opcode = ntohs(f.opcode);
    rate = ntohl(f.sample_rate);
    count = ntohl(f.sample_count);
    flags = ntohl(f.flags);

    switch (opcode)
    {
        case WS_CTRL_START:
            ws_set_streaming(1);
            if (ps)
                ps->need_status = 1;
            dg_ctrl_mark_status_pending(WS_CTRL_START);
            lws_callback_on_writable(wsi);
            break;
        case WS_CTRL_STOP:
            ws_set_streaming(0);
            if (ps)
                ps->need_status = 1;
            dg_ctrl_mark_status_pending(WS_CTRL_STOP);
            lws_callback_on_writable(wsi);
            break;
        case WS_CTRL_SET:
            ws_request_settings(rate, count, flags, 1);
            if (ps)
                ps->need_status = 1;
            dg_ctrl_mark_status_pending(WS_CTRL_SET);
            lws_callback_on_writable(wsi);
            break;
        case WS_CTRL_RTT:
            pthread_mutex_lock(&ws_ctrl_mu);
            ws_last_rtt_1e4_ms = rate;
            pthread_mutex_unlock(&ws_ctrl_mu);
            break;
        case WS_CTRL_METRICS:
            dg_client_decode_us = rate;
            dg_client_render_us = count;
            dg_client_metrics_seq = flags;
            dg_client_handler_us = rate + count;
            break;
        default:
            break;
    }
}

static int ws_callback(struct lws *wsi, enum lws_callback_reasons reason,
                       void *user, void *in, size_t len)
{
    WS_CLIENT_STATE *ps = (WS_CLIENT_STATE *)user;

    switch (reason)
    {
        case LWS_CALLBACK_ESTABLISHED:
            if (ps)
            {
                ps->last_seq = 0;
                ps->last_ping_us = 0;
                ps->ping_in_flight = 0;
                ps->need_status = 1;
            }
            lws_set_timer_usecs(wsi, WS_PING_INTERVAL_US);
            lws_callback_on_writable(wsi);
            break;
        case LWS_CALLBACK_TIMER:
            lws_callback_on_writable(wsi);
            lws_set_timer_usecs(wsi, WS_PING_INTERVAL_US);
            break;
        case LWS_CALLBACK_RECEIVE_PONG:
            if (ps && ps->ping_in_flight && ps->last_ping_us)
            {
                uint64_t now_us = ws_now_us();
                uint64_t rtt_us = now_us - ps->last_ping_us;
                uint64_t rtt_1e4_ms = rtt_us * 10u;

                if (rtt_1e4_ms > UINT32_MAX)
                    rtt_1e4_ms = UINT32_MAX;
                pthread_mutex_lock(&ws_ctrl_mu);
                ws_last_rtt_1e4_ms = (uint32_t)rtt_1e4_ms;
                pthread_mutex_unlock(&ws_ctrl_mu);
                ps->ping_in_flight = 0;
            }
            break;
        case LWS_CALLBACK_RECEIVE:
            if (lws_frame_is_binary(wsi))
                ws_handle_control_frame(wsi, ps, (const uint8_t *)in, len);
            break;
        case LWS_CALLBACK_SERVER_WRITEABLE:
        {
            uint8_t buf[LWS_PRE + WS_MAX_PAYLOAD];
            uint8_t ping_buf[LWS_PRE + 1];
            size_t n = 0;
            uint32_t seq = 0;
            int sent = 0;

            if (ps && ps->need_status)
            {
                WS_STATUS_FRAME st;
                uint32_t st_t0 = dg_usec_now();

                ws_fill_status(&st);
                memcpy(&buf[LWS_PRE], &st, sizeof(st));
                if (lws_write(wsi, &buf[LWS_PRE], sizeof(st), LWS_WRITE_BINARY) < 0)
                    return -1;
                dg_status_send_us = dg_usec_now() - st_t0;
                if (dg_ctrl_status_pending)
                {
                    dg_set_to_status_us = dg_usec_now() - dg_ctrl_recv_us;
                    dg_ctrl_status_pending = 0;
                }
                ps->need_status = 0;
                sent = 1;
            }

            if (!sent)
            {
                uint32_t slot_publish_us = 0;

                pthread_mutex_lock(&ws_mu);
                if (ps && ws_publish_seq > 0)
                {
                    uint32_t latest = ws_publish_seq;
                    uint32_t lag = latest - ps->last_seq;
                    const WS_RING_SLOT *slot = NULL;
                    int have = 0;

                    if (ps->last_seq == 0)
                    {
                        /* First frame: jump to latest (live scope). */
                        have = ws_ring_find(latest, &slot);
                        seq = latest;
                    }
                    else if (lag == 0)
                    {
                        have = 0;
                    }
                    else if (lag <= WS_RING_SLOTS)
                    {
                        /* Short stall: deliver next in-order frame. */
                        have = ws_ring_find(ps->last_seq + 1, &slot);
                        seq = ps->last_seq + 1;
                        if (!have)
                        {
                            have = ws_ring_find(latest, &slot);
                            seq = latest;
                        }
                    }
                    else
                    {
                        /* Too far behind: jump to latest (avoid stale backlog). */
                        have = ws_ring_find(latest, &slot);
                        seq = latest;
                    }

                    if (have && slot)
                    {
                        /* Real drop: this client skipped frames between last_seq and seq. */
                        if (ps->last_seq != 0 && seq > ps->last_seq + 1)
                            ws_drop_total += seq - ps->last_seq - 1;
                        memcpy(&buf[LWS_PRE], slot->data, slot->len);
                        n = slot->len;
                        slot_publish_us = slot->publish_done_us;
                    }
                }
                pthread_mutex_unlock(&ws_mu);

                if (n)
                {
                    uint32_t snd_t0 = dg_usec_now();
                    uint32_t queue_wait_us = 0;

                    if (slot_publish_us && snd_t0 >= slot_publish_us)
                        queue_wait_us = snd_t0 - slot_publish_us;

                    if (lws_write(wsi, &buf[LWS_PRE], n, LWS_WRITE_BINARY) < 0)
                        return -1;
                    dg_ws_send_us = dg_usec_now() - snd_t0;
                    dg_ws_send_bytes = (uint32_t)n;
                    dg_ws_send_seq = seq;
                    dg_last_queue_wait_us = queue_wait_us;
                    dg_last_send_seq = seq;
                    dg_emit_ws_send_metrics(seq, queue_wait_us, dg_ws_send_us);
                    if (ps)
                        ps->last_seq = seq;
                    sent = 1;
                }
            }

            if (!sent && ps)
            {
                uint64_t now_us = ws_now_us();

                if (!ps->ping_in_flight &&
                    (!ps->last_ping_us || now_us - ps->last_ping_us >= WS_PING_INTERVAL_US))
                {
                    ping_buf[LWS_PRE] = 0;
                    if (lws_write(wsi, &ping_buf[LWS_PRE], 1, LWS_WRITE_PING) < 0)
                        return -1;
                    ps->last_ping_us = now_us;
                    ps->ping_in_flight = 1;
                }
            }

            /* Re-arm only while there is queued work (avoids busy-spin). */
            if (ps && (ps->need_status || (ws_publish_seq > ps->last_seq)))
                lws_callback_on_writable(wsi);
            break;
        }
        default:
            break;
    }
    return 0;
}

static const struct lws_protocols ws_protocols[] = {
    {
        "adc-stream",
        ws_callback,
        sizeof(WS_CLIENT_STATE),
        WS_MAX_PAYLOAD
    },
    { NULL, NULL, 0, 0 }
};

static void *ws_service_loop(void *arg)
{
    (void)arg;
    while (ws_running)
        lws_service(ws_ctx, WS_SERVICE_TIMEOUT_MS);
    return NULL;
}

int ws_start(int port)
{
    struct lws_context_creation_info info;

    memset(&info, 0, sizeof(info));
    info.port = port;
    info.protocols = ws_protocols;
    info.pt_serv_buf_size = LWS_PRE + WS_MAX_PAYLOAD;
    info.gid = -1;
    info.uid = -1;

    ws_ctx = lws_create_context(&info);
    if (!ws_ctx)
        return 0;
    ws_running = 1;
    if (pthread_create(&ws_thread, NULL, ws_service_loop, NULL) != 0)
    {
        ws_running = 0;
        lws_context_destroy(ws_ctx);
        ws_ctx = NULL;
        return 0;
    }
    return 1;
}

void ws_stop(void)
{
    if (!ws_ctx)
        return;
    ws_running = 0;
    lws_cancel_service(ws_ctx);
    pthread_join(ws_thread, NULL);
    lws_context_destroy(ws_ctx);
    ws_ctx = NULL;
}

void ws_publish_batch(const uint32_t *samples, uint32_t count, uint32_t t0_us, uint32_t rate)
{
    WS_DATA_HDR hdr;
    WS_DATA_TRAILER tr;
    WS_RING_SLOT *slot;
    uint32_t i;
    uint32_t period_ns;
    uint32_t flags = 0;
    size_t off;
    uint32_t pub_t0 = dg_usec_now();

    if (count > MAX_SAMPS)
        count = MAX_SAMPS;

    period_ns = (rate > 0) ? (uint32_t)(1000000000ull / rate) : 0;
    if (ws_single)
        flags |= WS_STATUS_FLAG_SINGLE;
    else if (ws_pwm_hybrid)
        flags |= WS_STATUS_FLAG_PWM_HYBRID;
    else
        flags |= WS_STATUS_FLAG_DMA;
    if (continuous)
        flags |= WS_CTRL_FLAG_CONTINUOUS;

    hdr.magic = htonl(WS_DATA_MAGIC);
    hdr.sample_rate = htonl(rate);
    hdr.sample_count = htonl(count);
    hdr.t0_us = htonl(t0_us);

    pthread_mutex_lock(&ws_mu);
    ws_publish_seq++;
    slot = &ws_ring[(ws_publish_seq - 1) % WS_RING_SLOTS];

    /* Drops are counted per client in the send path (frames a client skipped). */
    memcpy(slot->data, &hdr, sizeof(hdr));
    off = sizeof(hdr);
    for (i = 0; i < count; i++)
    {
        uint32_t w = htonl(samples[i]);
        memcpy(slot->data + off, &w, sizeof(uint32_t));
        off += sizeof(uint32_t);
    }

    tr.magic = htonl(WS_TRAILER_MAGIC);
    tr.seq = htonl(ws_publish_seq);
    tr.drops = htonl(ws_drop_total);
    tr.overruns = htonl(overrun_total);
    tr.flags = htonl(flags);
    tr.period_ns = htonl(period_ns);
    tr.vref_mv = htonl(WS_VREF_MV);
    /* reserved: bit 8 = shift valid, bits 1:0 = MISO decode shift (WebClient reads this) */
    tr.reserved = htonl(0x100u | (adc_bit_shift & 3u));
    memcpy(slot->data + off, &tr, sizeof(tr));
    off += sizeof(tr);

    slot->len = off;
    slot->seq = ws_publish_seq;
    slot->publish_done_us = dg_usec_now();
    pthread_mutex_unlock(&ws_mu);

    dg_last_publish_us = dg_usec_now() - pub_t0;
    dg_last_frame_bytes = (uint32_t)off;
    dg_last_publish_seq = ws_publish_seq;

    if (verbose)
        fprintf(stderr, "ADCS frame: rate=%u count=%u t0=%u period_ns=%u\n",
                rate, count, t0_us, period_ns);

    if (ws_ctx)
        lws_callback_on_writable_all_protocol(ws_ctx, &ws_protocols[0]);
}

// Main program
int main(int argc, char *argv[])
{
    int args=0, f;
    float freq;

    printf("RPi ADC streamer v" VERSION "\n");
    while (argc > ++args)               // Process command-line args
    {
        if (argv[args][0] == '-')
        {
            switch (toupper(argv[args][1]))
            {
            case 'B':                   // -B: show buffer info
                show_buffer_info = 1;
                break;
            case 'C':                   // -C: continuous single-sample mode
                continuous = 1;
                break;
            case 'F':                   // -F: output format
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                    fprintf(stderr, "Error: no format value\n");
                else
                    data_format = atoi(argv[++args]);
                break;
            case 'I':                   // -I: number of input channels
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                    fprintf(stderr, "Error: no input chan count\n");
                else
                    in_chans = atoi(argv[++args]);
                break;
            case 'L':                   // -L: lockstep streaming
                lockstep = 1;
                break;
            case 'N':                   // -N: number of samples per block
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]) ||
                    (sample_count = atoi(argv[++args])) < 1)
                    fprintf(stderr, "Error: no sample count\n");
                else if (sample_count > MAX_SAMPS)
                {
                    fprintf(stderr, "Error: maximum sample count %u\n", MAX_SAMPS);
                    sample_count = MAX_SAMPS;
                }
                break;
            case 'R':                   // -R: sample rate (samples/sec)
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                    fprintf(stderr, "Error: no sample rate\n");
                else
                {
                    uint32_t r = (uint32_t)atoi(argv[++args]);

                    if (r == 0)
                        fprintf(stderr, "Error: sample rate must be > 0\n");
                    else
                    {
                        sample_rate = r;
                        cli_sample_rate = r;
                        sample_rate_set = 1;
                    }
                }
                break;
            case 'S':                   // -S: stream into named pipe (FIFO)
                if (args>=argc-1 || !argv[args+1][0])
                    fprintf(stderr, "Error: no FIFO name\n");
                else
                    fifo_name = argv[++args];
                break;
            case 'G':                   // -G: websocket target FPS
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                    fprintf(stderr, "Error: no fps value\n");
                else
                {
                    ws_target_fps = atoi(argv[++args]);
                    ws_target_fps_set = 1;
                }
                break;
            case 'D':                   // -D: paced polled batch (-W or -N)
                ws_force_dma = 1;
                break;
            case 'H':                   // -H: hardware DMA demo (iosoft 3-channel)
                hw_dma = 1;
                break;
            case 'P':                   // -P: PWM hybrid; -P <port> websocket port
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                    hw_pwm_hybrid = 1;
                else
                    websocket_port = atoi(argv[++args]);
                break;
            case 'U':                   // -U: force single-sample SPI (default for -W)
                ws_force_single = 1;
                ws_single = 1;
                break;
            case 'O':                   // -O: print websocket stream to stdout
                ws_print = 1;
                break;
            case 'T':                   // -T: test mode (ADC/SPI/PWM/DMA smoke + exec us)
                testmode = 1;
                break;
            case 'V':                   // -V: verbose mode (display hex data)
                verbose = 1;
                break;
            case 'Z':                   // -Z: lock -R; ignore WebClient sample-rate changes
                rate_locked = 1;
                break;
            case 'X':                   // -X <ns>: DMA overhead per sample used for the max rate
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                {
                    fprintf(stderr, "Error: -X requires nanoseconds (e.g. -X 1000)\n");
                    exit(1);
                }
                hw_overhead_ns = (uint32_t)atoi(argv[++args]);
                break;
            case 'Q':                   // -Q <start> <stop> <step>: offline sample-rate sweep
                if (args >= argc - 3 || !isdigit((int)argv[args+1][0]) ||
                    !isdigit((int)argv[args+2][0]) || !isdigit((int)argv[args+3][0]))
                {
                    fprintf(stderr, "Error: -Q requires <start_hz> <stop_hz> <step_hz>\n");
                    exit(1);
                }
                sweep_start = (uint32_t)atoi(argv[++args]);
                sweep_stop  = (uint32_t)atoi(argv[++args]);
                sweep_step  = (uint32_t)atoi(argv[++args]);
                if (sweep_start < 1000 || sweep_stop < sweep_start || sweep_step == 0)
                {
                    fprintf(stderr, "Error: -Q needs start >= 1000, stop >= start, step > 0\n");
                    exit(1);
                }
                break;
            case 'J':                   // -J <0|1|2>: MISO bit delay (right shift) for ADC decode
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]) || atoi(argv[args+1]) > 2)
                {
                    fprintf(stderr, "Error: -J requires 0, 1 or 2\n");
                    exit(1);
                }
                adc_bit_shift = (uint32_t)atoi(argv[++args]);
                adc_bit_shift_set = 1;
                break;
            case 'M':                   // -M: data gather CSV mode (1|2|3|4)
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                    fprintf(stderr, "Error: -M requires mode 1, 2, 3, or 4\n");
                else
                {
                    gather_mode = atoi(argv[++args]);
                    if (gather_mode < 1 || gather_mode > 4)
                    {
                        fprintf(stderr, "Error: gather mode must be 1, 2, 3, or 4\n");
                        gather_mode = 0;
                    }
                }
                break;
            case 'E':                   // -E: CSV output path for -M gather modes
                if (args>=argc-1 || !argv[args+1][0])
                    fprintf(stderr, "Error: no gather CSV path\n");
                else
                    gather_csv_path = argv[++args];
                break;
            case 'K':                   // -K: SPI clock Hz (10 kHz .. theoretical max SCLK)
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                    fprintf(stderr, "Error: -K requires SPI frequency in Hz\n");
                else
                {
                    uint32_t req = (uint32_t)atoi(argv[++args]);
                    uint32_t spi_max = rpi_spi_theoretical_max_hz();
                    uint32_t clamped = clamp_spi_freq_hz(req);

                    spi_freq_hz = clamped;
                    if (req != clamped)
                        fprintf(stderr,
                                "Note: -K %u clamped to %u Hz (range %u .. %u, SPI core %u Hz)\n",
                                req, clamped, MIN_SPI_FREQ_HZ, spi_max, spi_clock_hz);
                }
                break;
            case 'Y':                   // -Y: PWM pacing clock Hz (default 1M; auto-boost at high -R)
                if (args>=argc-1 || !isdigit((int)argv[args+1][0]))
                    fprintf(stderr, "Error: -Y requires PWM frequency in Hz\n");
                else
                {
                    uint32_t y = (uint32_t)atoi(argv[++args]);

                    if (y < 10000)
                        fprintf(stderr, "Error: -Y must be >= 10000 Hz\n");
                    else
                    {
                        pwm_freq_hz = y;
                        pwm_freq_set = 1;
                    }
                }
                break;
            case 'W':                   // -W: websocket streaming
                websocket_enabled = 1;
                break;
            default:
                printf("Error: unrecognised option '%s'\n", argv[args]);
                exit(1);
            }
        }
    }
    if (hw_dma && ws_force_dma)
        fprintf(stderr, "Note: -H hardware DMA takes precedence over -D\n");
    if (hw_dma && hw_pwm_hybrid)
        fprintf(stderr, "Note: -H hardware DMA takes precedence over -P\n");
    if (hw_pwm_hybrid && ws_force_dma)
        fprintf(stderr, "Note: -P PWM hybrid takes precedence over -D\n");
    if (gather_mode && !websocket_enabled)
    {
        if (!hw_dma || sample_count < 1)
        {
            fprintf(stderr, "Error: -M gather without -W requires -H and -N\n");
            exit(1);
        }
    }
    if (gather_mode == 4 && !hw_pwm_hybrid && !hw_dma)
    {
        fprintf(stderr, "Error: -M 4 requires -H (DG4H) or -P (DG4) capture mode\n");
        exit(1);
    }
    if (gather_mode == 4 && hw_pwm_hybrid && hw_dma)
    {
        fprintf(stderr, "Error: -M 4 with both -H and -P; use one capture mode only\n");
        exit(1);
    }
    if (gather_mode && gather_csv_path)
        dg_open_log();

    map_devices();
    map_uncached_mem(&vc_mem, VC_MEM_SIZE);
    signal(SIGINT, terminate);
    pwm_apply_sample_rate(sample_rate);
    f = init_spi((int)spi_freq_hz);
    spi_freq_actual = (uint32_t)f;
    if (!adc_bit_shift_set)
        adc_bit_shift = adc_shift_for_clock(spi_freq_actual);
    printf("ADC decode shift J=%u (%s)\n", adc_bit_shift,
           adc_bit_shift_set ? "-J" : "auto from the SPI clock");
    if (spi_freq_actual > 12600000u && spi_freq_actual < 16500000u)
        fprintf(stderr, "Note: SPI %u Hz sits where the ADC data flips between 1 and 2 bits late; "
                "expect glitches. Use <= 12.5 MHz or 17.857 MHz.\n", spi_freq_actual);
    else if (spi_freq_actual > 21500000u)
        fprintf(stderr, "Note: SPI %u Hz is above 21.5 MHz; the ADC data is 3+ bits late and cannot "
                "be decoded with -J 0..2.\n", spi_freq_actual);
    hw_max_sample_rate = hw_compute_max_rate(spi_freq_actual);
    printf("SPI core clock: %u Hz (theoretical max SCLK %u Hz)\n",
           spi_clock_hz, rpi_spi_theoretical_max_hz());
    if (spi_freq_actual != spi_freq_hz)
        printf("SPI clock: requested %u Hz, actual %u Hz (hw max dual-sample rate %u Hz)\n",
               spi_freq_hz, spi_freq_actual, hw_max_sample_rate);
    else
        printf("SPI clock: %u Hz (hw max dual-sample rate %u Hz)\n",
               spi_freq_actual, hw_max_sample_rate);

    if (sample_rate_set)
    {
        uint32_t req = sample_rate;
        sample_rate = ws_clamp_applied_rate(sample_rate);
        if (req > sample_rate)
            fprintf(stderr, "Note: -R %u clamped to hardware max %u Hz\n", req, sample_rate);
    }
    pwm_apply_sample_rate(sample_rate);
    if (hw_dma || hw_pwm_hybrid || testmode)
        pwm_log_config(sample_rate);
    if (hw_dma && sample_rate >= LAB_TARGET_SAMPLE_RATE_HZ &&
        spi_freq_actual < (LAB_TARGET_SAMPLE_RATE_HZ * SPI_CLKS_PER_DUAL_SAMPLE))
        fprintf(stderr, "Note: -R %u needs SPI >= %u Hz for -H; raise -K (max %u Hz)\n",
                sample_rate,
                LAB_TARGET_SAMPLE_RATE_HZ * SPI_CLKS_PER_DUAL_SAMPLE,
                rpi_spi_theoretical_max_hz());
    
    // Show buffer info if requested
    if (show_buffer_info)
        disp_buffer_info(sample_count);
    
    if (sweep_step)
    {
        if (!hw_dma)
        {
            fprintf(stderr, "Error: -Q requires -H (hardware DMA)\n");
            terminate(0);
        }
        hw_rate_sweep(sweep_start, sweep_stop, sweep_step);
        terminate(0);
    }

    if (testmode)
    {
        uint16_t p1, p2;
        uint32_t draw;
        uint32_t t_test0, t_step0, t_step1, step_us;
        uint32_t theory_spi_us = (spi_freq_actual > 0) ?
            (uint32_t)((uint64_t)SPI_CLKS_PER_DUAL_SAMPLE * 1000000ull / spi_freq_actual) : 0;

        t_test0 = dg_usec_now();

        spi_reset_polled();
        t_step0 = dg_usec_now();
        adc_get_dual_sample(&p1, &p2);
        t_step1 = dg_usec_now();
        step_us = t_step1 - t_step0;
        printf("Polled dual ADC: ADC1=%u ADC2=%u (%.3f V, %.3f V)  exec=%u us",
               p1, p2, ADC_VOLTAGE(p1), ADC_VOLTAGE(p2), step_us);
        if (theory_spi_us)
            printf("  (theory_spi=%u us)", theory_spi_us);
        printf("\n");

        t_step0 = dg_usec_now();
        printf("Testing %1.3f MHz SPI frequency: ", f/1e6);
        freq = test_spi_frequency(&vc_mem);
        t_step1 = dg_usec_now();
        step_us = t_step1 - t_step0;
        printf("%7.3f MHz  exec=%u us\n", freq, step_us);

        t_step0 = dg_usec_now();
        printf("Testing %5u Hz  PWM frequency: ", sample_rate);
        freq = test_pwm_frequency(&vc_mem);
        t_step1 = dg_usec_now();
        step_us = t_step1 - t_step0;
        printf("%7.3f Hz  exec=%u us\n", freq, step_us);

        t_step0 = dg_usec_now();
        if (test_adc_dma_single(&vc_mem, &draw))
        {
            t_step1 = dg_usec_now();
            step_us = t_step1 - t_step0;
            printf("DMA single-shot raw=0x%08X ADC1=%u ADC2=%u  exec=%u us\n",
                   draw, ADC1_RAW_VAL(draw), ADC2_RAW_VAL(draw), step_us);
        }
        else
        {
            t_step1 = dg_usec_now();
            step_us = t_step1 - t_step0;
            printf("DMA single-shot: no RX data (timeout)  exec=%u us\n", step_us);
        }

        if (hw_dma)
        {
            int nsamp = (sample_count >= 1) ? sample_count : 10;
            uint32_t batch_us = 0, fill_us = 0, fill_start = 0, achieved = 0;
            uint16_t h_adc1 = 0, h_adc2 = 0;
            uint32_t theory_capture = (sample_rate > 0 && nsamp > 0) ?
                (uint32_t)((uint64_t)nsamp * 1000000ull / sample_rate) : 0;
            uint32_t theory_fill = (spi_freq_actual > 0 && nsamp > 0) ?
                (uint32_t)((uint64_t)nsamp * SPI_CLKS_PER_DUAL_SAMPLE * 1000000ull /
                           spi_freq_actual) : 0;

            t_step0 = dg_usec_now();
            if (test_hw_dma_block(&vc_mem, nsamp, &batch_us, &fill_us, &fill_start,
                                  &achieved, &draw, &h_adc1, &h_adc2))
            {
                t_step1 = dg_usec_now();
                step_us = t_step1 - t_step0;
                printf("Hardware DMA (-H): N=%d applied=%u Hz raw[0]=0x%08X "
                       "ADC1=%u ADC2=%u (%.3f V, %.3f V)\n",
                       nsamp, sample_rate, draw, h_adc1, h_adc2,
                       ADC_VOLTAGE(h_adc1), ADC_VOLTAGE(h_adc2));
                printf("  fill=%u us (theory=%u) fill_start=%u  achieved=%u Hz (theory=%u Hz)  "
                       "exec=%u us\n",
                       fill_us, theory_fill, fill_start, achieved, sample_rate, step_us);
                printf("  pwm: f=%u range=%u duty=%u paced=%u Hz\n",
                       pwm_freq_hz, pwm_range, pwm_duty_from_range(pwm_range),
                       pwm_paced_rate_hz(pwm_freq_hz, pwm_range));
                if (theory_capture && batch_us)
                {
                    int32_t diff = (int32_t)batch_us - (int32_t)theory_capture;
                    if (diff < 0)
                        diff = -diff;
                    printf("  batch_us=%u  theory_capture=%u us  err=%u%%\n",
                           batch_us, theory_capture,
                           (uint32_t)((uint64_t)diff * 100ull / theory_capture));
                }
                if (nsamp > 0)
                {
                    uint32_t theory_period = (sample_rate > 0) ?
                        (uint32_t)(1000000ull / (uint32_t)sample_rate) : 0;
                    uint32_t theory_spi_one = theory_fill > 0 ?
                        theory_fill / (uint32_t)nsamp : theory_spi_us;
                    uint32_t cap_total = batch_us ? batch_us : fill_us;
                    uint32_t cap_avg_x1000 = cap_total ?
                        (uint32_t)((uint64_t)cap_total * 1000ull / (uint32_t)nsamp) : 0;
                    uint32_t fill_avg_x1000 = fill_us ?
                        (uint32_t)((uint64_t)fill_us * 1000ull / (uint32_t)nsamp) : 0;
                    uint32_t exec_avg_x1000 =
                        (uint32_t)((uint64_t)step_us * 1000ull / (uint32_t)nsamp);
                    uint32_t ach_period_x1000 = (achieved > 0) ?
                        (uint32_t)(1000000000ull / achieved) : 0;

                    printf("  avg/sample: capture=%u.%03u us (theory=%u)  "
                           "fill=%u.%03u us (theory_spi=%u)  "
                           "achieved_period=%u.%03u us  test_exec=%u.%03u us\n",
                           cap_avg_x1000 / 1000u, cap_avg_x1000 % 1000u, theory_period,
                           fill_avg_x1000 / 1000u, fill_avg_x1000 % 1000u, theory_spi_one,
                           ach_period_x1000 / 1000u, ach_period_x1000 % 1000u,
                           exec_avg_x1000 / 1000u, exec_avg_x1000 % 1000u);
                }
            }
            else
            {
                t_step1 = dg_usec_now();
                step_us = t_step1 - t_step0;
                printf("Hardware DMA (-H): buffer timeout (try -N 10 -R 20000)  exec=%u us\n",
                       step_us);
            }
        }

        printf("Test mode total exec=%u us\n", dg_usec_now() - t_test0);
        if (hw_dma)
            printf("Full stream: sudo ./rpi_adc_stream_web -W -H -K 12500000 -N 2000 -R 200000\n");
        else
            printf("Hardware DMA block demo: sudo ./rpi_adc_stream_web -T -H -N 100 -R 20000 -K 12500000\n");
        printf("PWM hybrid compare:      sudo ./rpi_adc_stream_web -W -N 100 -R 10000 -P -M 1\n");
    }
    else if (websocket_enabled)
    {
        int ws_active = 0;

        if (sample_rate_set)
            sample_rate = ws_clamp_applied_rate(sample_rate);
        else
            sample_rate = WS_DEFAULT_RATE;

        ws_requested_rate = sample_rate_set ? sample_rate : 0;
        ws_achieved_rate = 0;
        pwm_apply_sample_rate(sample_rate);

        if (sample_count < 1)
        {
            fprintf(stderr, "Error: -N sample_count required for websocket streaming\n");
            terminate(0);
        }
        if (!ws_start(websocket_port))
        {
            fprintf(stderr, "Error: failed to start websocket server\n");
            terminate(0);
        }
        printf("WebSocket server on port %d (subprotocol adc-stream)\n", websocket_port);
        if (hw_dma)
            printf("Capture mode: hardware-DMA (-H demo) | ring=%u | trailer=ADCT | status=ACK\n",
                   WS_RING_SLOTS);
        else if (hw_pwm_hybrid)
            printf("Capture mode: PWM-hybrid (-P) hardware pace + polled SPI | ring=%u | trailer=ADCT\n",
                   WS_RING_SLOTS);
        else if (ws_force_dma)
            printf("Capture mode: paced batch (-D) | ring=%u | trailer=ADCT | status=ACK\n",
                   WS_RING_SLOTS);
        else
            printf("Capture mode: single-SPI (default) | ring=%u | trailer=ADCT | status=ACK\n",
                   WS_RING_SLOTS);
        printf("Hardware max sample rate: %u Hz (dual ADS7883 @ %u Hz SPI, %u clocks/sample)\n",
               hw_max_sample_rate, spi_freq_actual, SPI_CLKS_PER_DUAL_SAMPLE);
        if (gather_mode)
        {
            printf("Data gather mode %d CSV -> %s\n", gather_mode,
                   gather_csv_path ? gather_csv_path : "stdout");
            if (gather_mode == 1)
            {
                printf("  Mode 1: DG1 per-sample timing (+ DG1H buffer row on -H)\n");
                if (hw_dma)
                    printf("    -H: DG1 actual_spi_us = amortized fill/N; DG1H has fill_start_us\n");
                printf("    actual_* vs theory_* pairs for spi/pace/period/rate\n");
            }
            else if (gather_mode == 2)
            {
                printf("  Mode 2: per-batch acquire+process summary\n");
                if (hw_dma)
                    printf("    -H: DG2 includes dma_a/b/c_us (handoff/fill) vs theory\n");
            }
            else if (gather_mode == 3)
            {
                printf("  Mode 3: mode 2 + WS publish/send/DG3W + queue_wait + SET latency + client METRICS\n");
                if (hw_dma)
                    printf("    -H: DG3 includes dma_a/b/c_us (handoff/fill) vs theory\n");
            }
            else if (gather_mode == 4)
            {
                if (hw_dma)
                    printf("  Mode 4: DG4H per-sample (-H hardware SPI-DMA)\n");
                else
                    printf("  Mode 4: DG4 per-sample (-P only) DMA-A pace ping-pong + polled SPI\n");
                printf("    actual_* vs theory_* for spi/pace/period/rate/DMA channels\n");
            }
        }

        ws_set_streaming(1);
        ws_request_settings(sample_rate, sample_count,
                            continuous ? WS_CTRL_FLAG_CONTINUOUS : 0, 0);

        if (hw_dma)
            ws_single = 0, ws_pwm_hybrid = 0;
        else if (hw_pwm_hybrid)
            ws_single = 0, ws_pwm_hybrid = 1;
        else if (ws_force_dma)
            ws_single = 0, ws_pwm_hybrid = 0;
        else
            ws_single = 1, ws_pwm_hybrid = 0;

        while (1)
        {
            int need_restart = 0;
            int streaming = 0;
            uint32_t next_rate = 0, next_count = 0, next_flags = 0;
            int mode_pending = 0;
            int next_single = 0;
            int next_pwm_hybrid = 0;

            pthread_mutex_lock(&ws_ctrl_mu);
            if (ws_ctrl_pending)
            {
                next_rate = ws_next_sample_rate;
                next_count = ws_next_sample_count;
                next_flags = ws_next_flags;
                ws_ctrl_pending = 0;
                need_restart = 1;
            }
            if (ws_mode_pending)
            {
                mode_pending = 1;
                next_single = ws_next_single;
                next_pwm_hybrid = ws_next_pwm_hybrid;
                ws_mode_pending = 0;
                need_restart = 1;
            }
            streaming = ws_streaming;
            pthread_mutex_unlock(&ws_ctrl_mu);

            if (need_restart)
            {
                if (next_rate > 0)
                    sample_rate = ws_clamp_applied_rate(next_rate);
                if (next_count > 0)
                    sample_count = next_count;
                if (next_flags & WS_CTRL_FLAG_CONTINUOUS)
                    continuous = 1;
                if (mode_pending && !ws_force_single && !ws_force_dma && !hw_dma && !hw_pwm_hybrid)
                {
                    if (next_pwm_hybrid)
                    {
                        ws_single = 0;
                        ws_pwm_hybrid = 1;
                    }
                    else if (next_single)
                    {
                        ws_single = 1;
                        ws_pwm_hybrid = 0;
                    }
                    else
                    {
                        ws_single = 0;
                        ws_pwm_hybrid = 0;
                    }
                }
                if (sample_rate > 0)
                    pwm_apply_sample_rate(sample_rate);
                if (verbose)
                    fprintf(stderr, "Applied settings: rate=%u count=%u (requested=%u)\n",
                            sample_rate, sample_count, ws_requested_rate);
            }

            if (streaming)
            {
                if (!ws_active || need_restart)
                {
                    if (ws_active)
                        adc_stream_stop();
                    if (hw_dma)
                    {
                        pwm_apply_sample_rate(sample_rate);
                        adc_dma_init(&vc_mem, sample_count, 0);
                        adc_stream_start();
                    }
                    ws_active = 1;
                    usec_start = 0;
                    printf("WS stream: N=%d applied_R=%u requested_R=%u mode=%s batch_fps~%.1f\n",
                           sample_count, sample_rate, ws_requested_rate,
                           hw_dma ? "hardware-DMA" :
                           ws_pwm_hybrid ? "PWM-hybrid" :
                           ws_force_dma ? "paced-DMA" : "single",
                           (sample_count > 0 && sample_rate > 0) ?
                           (double)sample_rate / sample_count : 0.0);
                }
                if (ws_single)
                    adc_stream_ws_single(sample_count);
                else if (hw_dma)
                {
                    if (!adc_stream_ws(&vc_mem, sample_count))
                        usleep(10);
                }
                else if (ws_pwm_hybrid)
                {
                    if (!adc_stream_ws_pwm_hybrid(&vc_mem, sample_count))
                        usleep(10);
                }
                else if (!adc_stream_ws_dma(&vc_mem, sample_count))
                    usleep(10);
            }
            else
            {
                if (ws_active)
                {
                    adc_stream_stop();
                    ws_active = 0;
                }
                usleep(1000);
            }
        }
    }
    else if (sample_count == 0)
    {
        uint16_t adc1_val, adc2_val;
        printf("SPI frequency %u Hz\n", f);
        
        if (continuous)
        {
            // Continuous mode: keep reading until Ctrl+C
            printf("Continuous mode (press Ctrl+C to stop)\n");
            
            if (show_buffer_info)
                disp_buffer_info(0);
            
            printf("ADC1_RAW,ADC1_BIN,ADC1_V,ADC2_RAW,ADC2_BIN,ADC2_V,TIME_us,BUFF_USED\n");
            
            uint32_t buff_used = 0;
            
            while (1)
            {
                // Get start time
                uint32_t t_start = *REG32(usec_regs, USEC_TIME);
                
                adc_get_dual_sample(&adc1_val, &adc2_val);
                
                // Get end time
                uint32_t t_end = *REG32(usec_regs, USEC_TIME);
                uint32_t elapsed = t_end - t_start;
                
                // Track buffer usage (bytes used so far)
                buff_used += SAMP_SIZE;
                
                // Convert to binary strings
                char adc1_bin[13], adc2_bin[13];
                for (int b = 11; b >= 0; b--) {
                    adc1_bin[11-b] = (adc1_val & (1 << b)) ? '1' : '0';
                    adc2_bin[11-b] = (adc2_val & (1 << b)) ? '1' : '0';
                }
                adc1_bin[12] = '\0';
                adc2_bin[12] = '\0';
                
                // Output: ADC1_RAW, ADC1_BINARY, ADC1_VOLTAGE, ADC2_RAW, ADC2_BINARY, ADC2_VOLTAGE, TIME_us
                printf("%u,%u,%s,%.9f,%u,%s,%.9f,%u,%u\n",
                    samp_total,
                    adc1_val, adc1_bin, ADC_VOLTAGE(adc1_val),
                    adc2_val, adc2_bin, ADC_VOLTAGE(adc2_val),
                    elapsed, buff_used);
                fflush(stdout);
                
                samp_total++;
                
                // Only use delay for low sample rates
                if (sample_rate < 10000)
                    usleep(1000000 / sample_rate);
            }
        }
        else
        {
            // Single sample mode with timing
            uint32_t t_start = *REG32(usec_regs, USEC_TIME);
            
            adc_get_dual_sample(&adc1_val, &adc2_val);
            
            uint32_t t_end = *REG32(usec_regs, USEC_TIME);
            uint32_t elapsed = t_end - t_start;
            
            // Convert to binary strings
            char adc1_bin[13], adc2_bin[13];
            for (int b = 11; b >= 0; b--) {
                adc1_bin[11-b] = (adc1_val & (1 << b)) ? '1' : '0';
                adc2_bin[11-b] = (adc2_val & (1 << b)) ? '1' : '0';
            }
            adc1_bin[12] = '\0';
            adc2_bin[12] = '\0';
            
            printf("ADC_1: RAW=%4u, BIN=%s, Voltage=%4.3fV\n", 
                   adc1_val, adc1_bin, ADC_VOLTAGE(adc1_val));
            printf("ADC_2: RAW=%4u, BIN=%s, Voltage=%4.3fV\n", 
                   adc2_val, adc2_bin, ADC_VOLTAGE(adc2_val));
            printf("Execution time: %u us\n", elapsed);
        }
    }
    else if (fifo_name)
    {
        if (create_fifo(fifo_name))
        {
            printf("Created FIFO '%s'\n", fifo_name);
            printf("Streaming %u samples per block at %u S/s %s%s\n",
                   sample_count, sample_rate, lockstep ? "(lockstep)" : "",
                   hw_dma ? " [hardware-DMA -H demo]" :
                   hw_pwm_hybrid ? " [PWM-hybrid -P]" : "");
            if (hw_dma)
            {
                adc_dma_init(&vc_mem, sample_count, 0);
                adc_stream_start();
                while (1)
                    do_streaming(&vc_mem, stream_buff, STREAM_BUFFLEN, sample_count);
            }
            else if (hw_pwm_hybrid)
            {
                while (1)
                {
                    adc_pwm_hybrid_capture(&vc_mem, sample_count);
                    do_streaming(&vc_mem, stream_buff, STREAM_BUFFLEN, sample_count);
                }
            }
            else
            {
                while (1)
                {
                    adc_dma_capture_paced(&vc_mem, sample_count);
                    do_streaming(&vc_mem, stream_buff, STREAM_BUFFLEN, sample_count);
                }
            }
        }
    }
    else
    {
        if (hw_dma)
        {
            printf("Reading %u samples at %u S/s (hardware-DMA -H demo)\n",
                   sample_count, sample_rate);
            adc_dma_init(&vc_mem, sample_count, 1);
            adc_stream_start();
            adc_stream_wait();
            if (gather_mode)
            {
                hw_dma_offline_gather(&vc_mem, sample_count);
                if (gather_csv_path)
                    printf("Gather CSV written to '%s'\n", gather_csv_path);
            }
            else
            {
                adc_stream_csv(&vc_mem, stream_buff, STREAM_BUFFLEN, sample_count);
                printf("%s", stream_buff);
            }
            adc_stream_stop();
        }
        else if (hw_pwm_hybrid)
        {
            printf("Reading %u samples at %u S/s (PWM-hybrid -P)\n",
                   sample_count, sample_rate);
            adc_pwm_hybrid_capture(&vc_mem, sample_count);
            adc_stream_csv(&vc_mem, stream_buff, STREAM_BUFFLEN, sample_count);
            printf("%s", stream_buff);
        }
        else
        {
            printf("Reading %u samples at %u S/s\n", sample_count, sample_rate);
            adc_dma_capture_paced(&vc_mem, sample_count);
            adc_stream_csv(&vc_mem, stream_buff, STREAM_BUFFLEN, sample_count);
            printf("%s", stream_buff);
        }
    }
    terminate(0);
}

// Catastrophic failure in initial setup
void fail(char *s)
{
    printf(s);
    terminate(0);
}

// Free memory & peripheral mapping and exit
void terminate(int sig)
{
    printf("Closing\n");

    dg_close_log();
    ws_stop();

    adc_pwm_hybrid_pace_stop();
    if (hw_dma_channels_live)
    {
        stop_pwm();
        stop_dma(DMA_CHAN_A);
        stop_dma(DMA_CHAN_B);
        stop_dma(DMA_CHAN_C);
        hw_dma_channels_live = 0;
    }
    spi_disable();
    stop_dma(DMA_CHAN_A);
    stop_dma(DMA_CHAN_B);
    stop_dma(DMA_CHAN_C);
    unmap_periph_mem(&vc_mem);
    unmap_periph_mem(&usec_regs);
    unmap_periph_mem(&pwm_regs);
    unmap_periph_mem(&clk_regs);
    unmap_periph_mem(&spi_regs);
    unmap_periph_mem(&dma_regs);
    unmap_periph_mem(&gpio_regs);
    if (fifo_name)
        destroy_fifo(fifo_name, fifo_fd);
    if (samp_total)
        printf("Total samples %u, overruns %u, buffer utilization = %u bytes\n", samp_total, overrun_total, samp_total * SAMP_SIZE);
    exit(0);
}

// Map GPIO, DMA and SPI registers into virtual mem (user space)
// If any of these fail, program will be terminated
void map_devices(void)
{
    map_periph(&gpio_regs, (void *)GPIO_BASE, PAGE_SIZE);
    map_periph(&dma_regs, (void *)DMA_BASE, PAGE_SIZE);
    map_periph(&spi_regs, (void *)SPI0_BASE, PAGE_SIZE);
    map_periph(&clk_regs, (void *)CLK_BASE, PAGE_SIZE);
    map_periph(&pwm_regs, (void *)PWM_BASE, PAGE_SIZE);
    map_periph(&usec_regs, (void *)USEC_BASE, PAGE_SIZE);
}

// Get uncached memory
 void get_uncached_mem(MEM_MAP *mp, int size)
{
    if (!map_uncached_mem(mp, size))
        fail("Error: can't allocate uncached memory\n");
}

// Fetch single sample from ADC channel 0 or 1
int adc_get_sample(int chan)
{
    uint8_t txdata[ADC_RAW_LEN] = ADC_REQUEST(chan > 0);
    uint8_t rxdata[ADC_RAW_LEN];

    spi_cs(1);
    spi_xfer(txdata, rxdata, sizeof(txdata));
    spi_cs(0);
    if (verbose)
    {
        for (int i=0; i<ADC_RAW_LEN; i++)
            printf("%02X ", rxdata[i]);
        printf("\n");
    }
    return(ADC_RAW_VAL(*(uint16_t *)rxdata));
}

// Fetch single sample from both ADCs (dual ADS7883). Returns raw 32-bit SPI frame.
static uint32_t adc_get_dual_sample(uint16_t *adc1_val, uint16_t *adc2_val)
{
    uint8_t txdata[ADC_RAW_LEN] = {0xFF, 0xFF, 0x00, 0x00};
    uint8_t rxdata[ADC_RAW_LEN];
    uint32_t raw32;

    spi_cs(1);
    spi_xfer(txdata, rxdata, sizeof(txdata));
    spi_cs(0);

    if (verbose)
    {
        printf("Raw bytes: ");
        for (int i = 0; i < ADC_RAW_LEN; i++)
            printf("%02X ", rxdata[i]);
        printf("\n");
    }

    raw32 = ((uint32_t)rxdata[0] << 24) | ((uint32_t)rxdata[1] << 16) |
            ((uint32_t)rxdata[2] << 8) | (uint32_t)rxdata[3];
    *adc1_val = ADC1_RAW_VAL(raw32);
    *adc2_val = ADC2_RAW_VAL(raw32);
    return(raw32);
}

// Definitions for SPI frequency test
#define SPI_TEST_TI  (DMA_DEST_DREQ | (DMA_SPI_TX_DREQ << 16) | DMA_WAIT_RESP  | DMA_CB_SRCE_INC)
#define TEST_NSAMPS  10

typedef struct {
    DMA_CB cbs[NUM_CBS];
    uint32_t txd[TEST_NSAMPS], val;
    volatile uint32_t usecs[2];
} TEST_DMA_DATA;

// Test SPI frequency
float test_spi_frequency(MEM_MAP *mp)
{
    TEST_DMA_DATA *dp=mp->virt;
    TEST_DMA_DATA dma_data = {
        .txd = {0,0,0,0,0,0,0,0,0,0}, .usecs = {0, 0},
        .cbs = {
        // Tx output: 2 initial transfers, then 10 timed transfers
            {SPI_TEST_TI, MEM(mp, dp->txd), REG(spi_regs, SPI_FIFO),           2*4, 0, CBS(1), 0}, // 0
            {SPI_TEST_TI, REG(usec_regs, USEC_TIME), MEM(mp, &dp->usecs[0]),     4, 0, CBS(2), 0}, // 1
            {SPI_TEST_TI, MEM(mp, dp->txd), REG(spi_regs, SPI_FIFO), TEST_NSAMPS*4, 0, CBS(3), 0}, // 2
            {SPI_TEST_TI, REG(usec_regs, USEC_TIME), MEM(mp, &dp->usecs[1]),     4, 0, 0,      0}, // 3
        }
    };
    memcpy(dp, &dma_data, sizeof(dma_data));                // Copy DMA data into uncached memory
    *REG32(spi_regs, SPI_DC) = (8<<24)|(1<<16)|(8<<8)|1;    // Set DMA priorities
    *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR;                // Clear SPI FIFOs
    start_dma(mp, DMA_CHAN_A, &dp->cbs[0], 0);              // Start SPI Tx DMA
    *REG32(spi_regs, SPI_DLEN) = (TEST_NSAMPS + 2) * 4;     // Set data length, and SPI flags
    *REG32(spi_regs, SPI_CS) = SPI_TFR_ACT | SPI_DMA_EN;
    dma_wait(DMA_CHAN_A);                                   // Wait until complete
    *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR;                // Clear accumulated Rx data
    return(dp->usecs[1] > dp->usecs[0] ?
           32.0 * TEST_NSAMPS / (dp->usecs[1] - dp->usecs[0]) : 0);
}

// Test PWM frequency
float test_pwm_frequency(MEM_MAP *mp)
{
    TEST_DMA_DATA *dp=mp->virt;
    TEST_DMA_DATA dma_data = {
        .val = pwm_range, .usecs = {0, 0},
        .cbs = {
        // Tx output: 2 initial transfers, then timed transfer
            {PWM_TI, MEM(mp, &dp->val),         REG(pwm_regs, PWM_FIF1), 4, 0, CBS(1), 0}, // 0
            {PWM_TI, MEM(mp, &dp->val),         REG(pwm_regs, PWM_FIF1), 4, 0, CBS(2), 0}, // 1
            {PWM_TI, REG(usec_regs, USEC_TIME), MEM(mp, &dp->usecs[0]),  4, 0, CBS(3), 0}, // 2
            {PWM_TI, MEM(mp, &dp->val),         REG(pwm_regs, PWM_FIF1), 4, 0, CBS(4), 0}, // 3
            {PWM_TI, REG(usec_regs, USEC_TIME), MEM(mp, &dp->usecs[1]),  4, 0, 0,      0}, // 4
        }
    };
    memcpy(dp, &dma_data, sizeof(dma_data));                // Copy DMA data into uncached memory
    *REG32(spi_regs, SPI_DC) = (8<<24)|(1<<16)|(8<<8)|1;    // Set DMA priorities
    init_pwm((int)pwm_freq_hz, pwm_range, PWM_VALUE);               // Initialise PWM
    *REG32(pwm_regs, PWM_DMAC) = PWM_DMAC_ENAB | PWM_ENAB;  // Enable PWM DMA
    start_dma(mp, DMA_CHAN_A, &dp->cbs[0], 0);              // Start DMA
    start_pwm();                                            // Start PWM
    dma_wait(DMA_CHAN_A);                                   // Wait until complete
    stop_pwm();                                             // Stop PWM
    return(dp->usecs[1] > dp->usecs[0] ? 1e6 / (dp->usecs[1] - dp->usecs[0]) : 0);
}

typedef struct {
    /*
     * LABSoft -H DMA layout (see LAB_Oscilloscope.cpp config_dma_cb):
     *   cbs[0-3]  SPI RX double-buffer ping-pong
     *   cbs[4-5]  SPI RX single-buffer alternate (unused; kept for parity)
     *   cbs[6]    SPI TX self-loop
     *   cbs[7-10] PWM pacing: duty -> CS fifo clr -> DLEN -> CS start -> cb7
     */
    DMA_CB cbs[NUM_CBS];
    uint32_t spi_samp_size;
    uint32_t spi_cs;
    uint32_t spi_cs_fifo_reset;
    uint32_t pwm_duty_cycle;
    uint32_t tx_word;
    volatile uint32_t usecs[2], states[2];
    uint32_t rxd1[MAX_SAMPS], rxd2[MAX_SAMPS];
    /* -P PWM hybrid (DMA-A pace only; SPI polled) */
    uint32_t pwm_val;
    uint32_t pace_vals[2];
    volatile uint32_t pace_flag;
    DMA_CB pace_cbs[4];
} ADC_DMA_DATA;

#define MEM_WT_TI  (DMA_WAIT_RESP)

static int pwm_hybrid_active;

/*
 * PWM hybrid pacing (Tier 1) — DMA-A pace tick + polled SPI for sample data.
 * Polled golden path: manual CS + 4x8-bit SPI FIFO writes {FF,FF,00,00}.
 * -H path uses full LABSoft 3-DMA chain (see hw_dma_config_cbs).
 *
 * Hybrid: DMA channel A loops PWM_TI writes to PWM FIF1 (hardware sample
 * period). After each period, a DMA mem-write toggles pace_flag so the CPU
 * can wait without usleep(). Each tick calls adc_get_dual_sample() (polled).
 *
 * PWM range: pwm_range = (pwm_freq_hz * 2) / sample_rate  (iosoft mark-space).
 * HW max dual rate: spi_freq_actual / 32 (31250 Hz at 1 MHz SPI by default).
 */
#define PACE_CBS(mp, dp, n)  MEM_BUS_ADDR(mp, &dp->pace_cbs[(n)])

static void adc_pwm_hybrid_pace_start(MEM_MAP *mp)
{
    ADC_DMA_DATA *dp = mp->virt;

    dp->pwm_val = pwm_range;
    dp->pace_vals[0] = 0;
    dp->pace_vals[1] = 1;
    dp->pace_flag = 0;

    dp->pace_cbs[0].ti = PWM_TI;
    dp->pace_cbs[0].srce_ad = MEM(mp, &dp->pwm_val);
    dp->pace_cbs[0].dest_ad = REG(pwm_regs, PWM_FIF1);
    dp->pace_cbs[0].tfr_len = 4;
    dp->pace_cbs[0].stride = 0;
    dp->pace_cbs[0].next_cb = PACE_CBS(mp, dp, 1);
    dp->pace_cbs[0].debug = 0;

    dp->pace_cbs[1].ti = MEM_WT_TI;
    dp->pace_cbs[1].srce_ad = MEM(mp, &dp->pace_vals[1]);
    dp->pace_cbs[1].dest_ad = MEM(mp, &dp->pace_flag);
    dp->pace_cbs[1].tfr_len = 4;
    dp->pace_cbs[1].stride = 0;
    dp->pace_cbs[1].next_cb = PACE_CBS(mp, dp, 2);
    dp->pace_cbs[1].debug = 0;

    dp->pace_cbs[2].ti = PWM_TI;
    dp->pace_cbs[2].srce_ad = MEM(mp, &dp->pwm_val);
    dp->pace_cbs[2].dest_ad = REG(pwm_regs, PWM_FIF1);
    dp->pace_cbs[2].tfr_len = 4;
    dp->pace_cbs[2].stride = 0;
    dp->pace_cbs[2].next_cb = PACE_CBS(mp, dp, 3);
    dp->pace_cbs[2].debug = 0;

    dp->pace_cbs[3].ti = MEM_WT_TI;
    dp->pace_cbs[3].srce_ad = MEM(mp, &dp->pace_vals[0]);
    dp->pace_cbs[3].dest_ad = MEM(mp, &dp->pace_flag);
    dp->pace_cbs[3].tfr_len = 4;
    dp->pace_cbs[3].stride = 0;
    dp->pace_cbs[3].next_cb = PACE_CBS(mp, dp, 0);
    dp->pace_cbs[3].debug = 0;

    stop_dma(DMA_CHAN_A);
    init_pwm((int)pwm_freq_hz, pwm_range, PWM_VALUE);
    *REG32(pwm_regs, PWM_DMAC) = PWM_DMAC_ENAB | PWM_ENAB;
    start_dma(mp, DMA_CHAN_A, &dp->pace_cbs[0], 0);
    start_pwm();
    pwm_hybrid_active = 1;
}

void adc_pwm_hybrid_pace_stop(void)
{
    if (!pwm_hybrid_active)
        return;
    stop_pwm();
    stop_dma(DMA_CHAN_A);
    pwm_hybrid_active = 0;
}

static void adc_pwm_hybrid_wait_tick(volatile uint32_t *pace_flag, uint32_t *last_flag,
                                     uint32_t *wait_us)
{
    uint32_t t0 = dg_usec_now();

    while (*pace_flag == *last_flag)
        ;
    *wait_us = dg_usec_now() - t0;
    *last_flag = *pace_flag;
}

void adc_pwm_hybrid_capture(MEM_MAP *mp, int nsamp)
{
    ADC_DMA_DATA *dp = mp->virt;
    uint32_t i, t0;
    uint32_t batch_seq = dg_batch_seq + 1;
    uint32_t last_pace = 0;

    dg_paced_spi_sum = dg_paced_pack_sum = dg_paced_sleep_sum = 0;
    dg_paced_spi_min = 0xFFFFFFFFu;
    dg_paced_spi_max = 0;

    spi_reset_polled();
    adc_pwm_hybrid_pace_start(mp);
    t0 = dg_usec_now();
    last_pace = dp->pace_flag;

    for (i = 0; i < (uint32_t)nsamp; i++)
    {
        uint32_t t_spi0, t_spi1, spi_us, pack_us = 0, pace_us = 0;
        uint16_t adc1, adc2;

        dg_mode1_iter_mark(i);
        if (gather_mode == 4)
            dg_mode4_iter_mark(i);
        adc_pwm_hybrid_wait_tick(&dp->pace_flag, &last_pace, &pace_us);

        t_spi0 = dg_usec_now();
        dp->rxd1[i] = adc_get_dual_sample(&adc1, &adc2);
        t_spi1 = dg_usec_now();
        spi_us = t_spi1 - t_spi0;
        pack_us = 0;

        dg_paced_spi_sum += spi_us;
        dg_paced_pack_sum += pack_us;
        dg_paced_sleep_sum += pace_us;
        if (spi_us < dg_paced_spi_min)
            dg_paced_spi_min = spi_us;
        if (spi_us > dg_paced_spi_max)
            dg_paced_spi_max = spi_us;

        if (gather_mode == 1)
            dg_mode1_store(i, spi_us, pack_us, pace_us, adc1, adc2);
        else if (gather_mode == 4)
            dg_mode4_store(i, spi_us, pack_us, pace_us, last_pace, adc1, adc2);
    }

    {
        uint32_t batch_us = dg_usec_now() - t0;

        if (gather_mode == 1)
            dg_emit_mode1_flush(batch_seq, DG_CAP_PWM_HYBRID, (uint32_t)nsamp, batch_us);
        else if (gather_mode == 4)
            dg_emit_mode4_flush(batch_seq, (uint32_t)nsamp, batch_us);
    }

    adc_pwm_hybrid_pace_stop();
    dp->usecs[0] = t0;
    dp->states[0] = 1;
    dp->states[1] = 0;
}

static void hw_dma_update_pwm_duty(MEM_MAP *mp)
{
    ADC_DMA_DATA *dp = mp->virt;

    dp->pwm_duty_cycle = pwm_duty_from_range(pwm_range);
}

static void hw_dma_prepare_peripherals(void)
{
    *REG32(spi_regs, SPI_DC) = (8 << 24) | (4 << 16) | (8 << 8) | 1;
    *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR;
    *REG32(spi_regs, SPI_CS) = SPI_DMA_EN | ADC_CE_NUM;
    init_pwm((int)pwm_freq_hz, pwm_range, PWM_VALUE);
    *REG32(pwm_regs, PWM_DMAC) = (1u << 31) | (8 << 8) | (1 << 0);
}

/*
 * LABSoft config_dma_cb() port + DMA USEC snapshot before each RX block.
 * Channel B CB0-5: USEC->usecs[0], RX rxd1, status[0], USEC->usecs[1], RX rxd2, status[1].
 * Channel C: CB6 SPI TX self-loop. Channel A: CB7-10 PWM cycle.
 */
static void hw_dma_config_cbs(MEM_MAP *mp, int nsamp, int single)
{
    ADC_DMA_DATA *dp = mp->virt;
    uint32_t block_len = (uint32_t)nsamp * 4u;

    dp->spi_samp_size = 4;
    dp->spi_cs = HW_SPI_CS_TA_DMA;
    dp->spi_cs_fifo_reset = HW_SPI_CS_FIFO_RST;
    dp->tx_word = DUAL_ADC_DMA_TX;
    hw_dma_update_pwm_duty(mp);
    dp->usecs[0] = 0;
    dp->usecs[1] = 0;
    dp->states[0] = 0;
    dp->states[1] = 0;

    dp->cbs[0].ti = HW_USEC_TI;
    dp->cbs[0].srce_ad = REG(usec_regs, USEC_TIME);
    dp->cbs[0].dest_ad = MEM(mp, &dp->usecs[0]);
    dp->cbs[0].tfr_len = 4;
    dp->cbs[0].stride = 0;
    dp->cbs[0].next_cb = CBS(1);
    dp->cbs[0].debug = 0;

    dp->cbs[1].ti = HW_SPI_RX_TI;
    dp->cbs[1].srce_ad = REG(spi_regs, SPI_FIFO);
    dp->cbs[1].dest_ad = MEM(mp, dp->rxd1);
    dp->cbs[1].tfr_len = block_len;
    dp->cbs[1].stride = 0;
    dp->cbs[1].next_cb = CBS(2);
    dp->cbs[1].debug = 0;

    dp->cbs[2].ti = HW_SPI_RX_STA_TI;
    dp->cbs[2].srce_ad = REG(spi_regs, SPI_CS);
    dp->cbs[2].dest_ad = MEM(mp, &dp->states[0]);
    dp->cbs[2].tfr_len = 4;
    dp->cbs[2].stride = 0;
    dp->cbs[2].next_cb = single ? 0 : CBS(3);
    dp->cbs[2].debug = 0;

    dp->cbs[3].ti = HW_USEC_TI;
    dp->cbs[3].srce_ad = REG(usec_regs, USEC_TIME);
    dp->cbs[3].dest_ad = MEM(mp, &dp->usecs[1]);
    dp->cbs[3].tfr_len = 4;
    dp->cbs[3].stride = 0;
    dp->cbs[3].next_cb = CBS(4);
    dp->cbs[3].debug = 0;

    dp->cbs[4].ti = HW_SPI_RX_TI;
    dp->cbs[4].srce_ad = REG(spi_regs, SPI_FIFO);
    dp->cbs[4].dest_ad = MEM(mp, dp->rxd2);
    dp->cbs[4].tfr_len = block_len;
    dp->cbs[4].stride = 0;
    dp->cbs[4].next_cb = CBS(5);
    dp->cbs[4].debug = 0;

    dp->cbs[5].ti = HW_SPI_RX_STA_TI;
    dp->cbs[5].srce_ad = REG(spi_regs, SPI_CS);
    dp->cbs[5].dest_ad = MEM(mp, &dp->states[1]);
    dp->cbs[5].tfr_len = 4;
    dp->cbs[5].stride = 0;
    dp->cbs[5].next_cb = CBS(0);
    dp->cbs[5].debug = 0;

    dp->cbs[6].ti = HW_SPI_TX_TI;
    dp->cbs[6].srce_ad = MEM(mp, &dp->tx_word);
    dp->cbs[6].dest_ad = REG(spi_regs, SPI_FIFO);
    dp->cbs[6].tfr_len = 4;
    dp->cbs[6].stride = 0;
    dp->cbs[6].next_cb = CBS(6);
    dp->cbs[6].debug = 0;

    dp->cbs[7].ti = HW_PWM_TI;
    dp->cbs[7].srce_ad = MEM(mp, &dp->pwm_duty_cycle);
    dp->cbs[7].dest_ad = REG(pwm_regs, PWM_FIF1);
    dp->cbs[7].tfr_len = 4;
    dp->cbs[7].stride = 0;
    dp->cbs[7].next_cb = CBS(8);
    dp->cbs[7].debug = 0;

    dp->cbs[8].ti = HW_PWM_TI;
    dp->cbs[8].srce_ad = MEM(mp, &dp->spi_cs_fifo_reset);
    dp->cbs[8].dest_ad = REG(spi_regs, SPI_CS);
    dp->cbs[8].tfr_len = 4;
    dp->cbs[8].stride = 0;
    dp->cbs[8].next_cb = CBS(9);
    dp->cbs[8].debug = 0;

    dp->cbs[9].ti = HW_PWM_TI;
    dp->cbs[9].srce_ad = MEM(mp, &dp->spi_samp_size);
    dp->cbs[9].dest_ad = REG(spi_regs, SPI_DLEN);
    dp->cbs[9].tfr_len = 4;
    dp->cbs[9].stride = 0;
    dp->cbs[9].next_cb = CBS(10);
    dp->cbs[9].debug = 0;

    dp->cbs[10].ti = HW_PWM_TI;
    dp->cbs[10].srce_ad = MEM(mp, &dp->spi_cs);
    dp->cbs[10].dest_ad = REG(spi_regs, SPI_CS);
    dp->cbs[10].tfr_len = 4;
    dp->cbs[10].stride = 0;
    dp->cbs[10].next_cb = CBS(7);
    dp->cbs[10].debug = 0;
}

static void spi_prepare_dma(void)
{
    *REG32(spi_regs, SPI_DC) = (8 << 24) | (4 << 16) | (8 << 8) | 1;
    *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR;
    *REG32(spi_regs, SPI_CS) = SPI_DMA_EN | ADC_CE_NUM;
}

/* One SPI DMA transfer + CPU RX read — Phase 1 (-T) smoke test for channel C */
static int adc_dma_read_sample(MEM_MAP *mp, uint32_t *raw_out)
{
    ADC_DMA_DATA *dp = mp->virt;
    int n;

    dp->tx_word = DUAL_ADC_DMA_TX;
    dp->cbs[6].ti = HW_SPI_TX_TI;
    dp->cbs[6].srce_ad = MEM(mp, &dp->tx_word);
    dp->cbs[6].dest_ad = REG(spi_regs, SPI_FIFO);
    dp->cbs[6].tfr_len = 4;
    dp->cbs[6].stride = 0;
    dp->cbs[6].next_cb = 0;
    dp->cbs[6].debug = 0;

    spi_prepare_dma();
    stop_dma(DMA_CHAN_C);
    start_dma(mp, DMA_CHAN_C, &dp->cbs[6], 0);
    *REG32(spi_regs, SPI_DLEN) = 4;
    *REG32(spi_regs, SPI_CS) = HW_SPI_CS_TA_DMA | SPI_FIFO_CLR;
    dma_wait(DMA_CHAN_C);

    for (n = 0; n < 2000; n++)
    {
        if (*REG32(spi_regs, SPI_CS) & SPI_RXD)
        {
            *raw_out = hw_dma_raw_from_spi(*REG32(spi_regs, SPI_FIFO));
            return(1);
        }
        usleep(1);
    }
    return(0);
}

// Capture block at sample_rate using polled dual-SPI (reliable on ADS7883+NAND gates).
// Hardware SPI-DMA (DMA_EN 32-bit FIFO) returns garbled data on this board; -T shows that.
void adc_dma_capture_paced(MEM_MAP *mp, int nsamp)
{
    ADC_DMA_DATA *dp = mp->virt;
    uint32_t i, t0;
    uint32_t batch_seq = dg_batch_seq + 1;

    dg_paced_spi_sum = dg_paced_pack_sum = dg_paced_sleep_sum = 0;
    dg_paced_spi_min = 0xFFFFFFFFu;
    dg_paced_spi_max = 0;

    spi_reset_polled();
    t0 = dg_usec_now();

    for (i = 0; i < (uint32_t)nsamp; i++)
    {
        uint32_t t_spi0, t_spi1, spi_us, pack_us = 0, sleep_us = 0;
        uint16_t adc1, adc2;

        dg_mode1_iter_mark(i);
        t_spi0 = dg_usec_now();
        dp->rxd1[i] = adc_get_dual_sample(&adc1, &adc2);
        t_spi1 = dg_usec_now();
        spi_us = t_spi1 - t_spi0;
        pack_us = 0;

        if (sample_rate > 0)
        {
            uint32_t elapsed = spi_us + pack_us;
            uint32_t target_us = 1000000u / (uint32_t)sample_rate;
            if (elapsed < target_us)
            {
                uint32_t t_sleep0 = dg_usec_now();
                usleep(target_us - elapsed);
                sleep_us = dg_usec_now() - t_sleep0;
            }
        }

        dg_paced_spi_sum += spi_us;
        dg_paced_pack_sum += pack_us;
        dg_paced_sleep_sum += sleep_us;
        if (spi_us < dg_paced_spi_min)
            dg_paced_spi_min = spi_us;
        if (spi_us > dg_paced_spi_max)
            dg_paced_spi_max = spi_us;

        if (gather_mode == 1)
            dg_mode1_store(i, spi_us, pack_us, sleep_us, adc1, adc2);
    }

    if (gather_mode == 1)
        dg_emit_mode1_flush(batch_seq, DG_CAP_PACED, (uint32_t)nsamp,
                            dg_usec_now() - t0);

    dp->usecs[0] = t0;
    dp->states[0] = 1;
    dp->states[1] = 0;
}

// One dual-ADC sample via SPI DMA (no PWM pacing) — diagnostic for -T
int test_adc_dma_single(MEM_MAP *mp, uint32_t *raw_out)
{
    stop_pwm();
    stop_dma(DMA_CHAN_A);
    stop_dma(DMA_CHAN_B);
    stop_dma(DMA_CHAN_C);
    hw_dma_channels_live = 0;
    if (!adc_dma_read_sample(mp, raw_out))
        return(0);
    *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR;
    return(1);
}

/*
 * -T -H: one ping-pong buffer through full LABSoft 3-DMA chain (PWM + SPI RX/TX).
 * nsamp defaults to 10 when -N omitted.
 */
static int test_hw_dma_block(MEM_MAP *mp, int nsamp, uint32_t *batch_us, uint32_t *fill_us,
                             uint32_t *fill_start_us, uint32_t *achieved_hz,
                             uint32_t *raw0, uint16_t *adc1, uint16_t *adc2)
{
    ADC_DMA_DATA *dp = mp->virt;
    uint32_t n;

    if (batch_us)
        *batch_us = 0;
    if (fill_us)
        *fill_us = 0;
    if (fill_start_us)
        *fill_start_us = 0;
    if (achieved_hz)
        *achieved_hz = 0;

    adc_dma_init(mp, nsamp, 1);
    adc_stream_start();
    adc_stream_wait();

    for (n = 0; n < 2; n++)
    {
        if (dp->states[n])
        {
            uint32_t ready_us = dg_usec_now();
            uint32_t fill_start = dp->usecs[n];
            const uint32_t *src = n ? (const uint32_t *)dp->rxd2 :
                                    (const uint32_t *)dp->rxd1;
            uint32_t bu = 0, fu = 0;

            hw_dma_copy_samples(rx_buff, src, nsamp);
            if (fill_start != 0 && ready_us >= fill_start)
            {
                bu = ready_us - fill_start;
                fu = bu;
            }
            if (fill_start_us)
                *fill_start_us = fill_start;
            if (fill_us)
                *fill_us = fu;
            if (batch_us)
                *batch_us = bu;
            if (achieved_hz && bu > 0)
                *achieved_hz = ws_measure_achieved_rate((uint32_t)nsamp, bu);
            if (raw0 && nsamp > 0)
            {
                *raw0 = rx_buff[0];
                if (adc1)
                    *adc1 = ADC1_RAW_VAL(rx_buff[0]);
                if (adc2)
                    *adc2 = ADC2_RAW_VAL(rx_buff[0]);
            }
            dp->states[n] = 0;
            adc_stream_stop();
            return(1);
        }
    }

    adc_stream_stop();
    return(0);
}

/* Initialise LABSoft-style 3-DMA capture; sampling gated by PWM start/stop only */
void adc_dma_init(MEM_MAP *mp, int nsamp, int single)
{
    ADC_DMA_DATA *dp = mp->virt;

    stop_pwm();
    hw_dma_sampling = 0;
    hw_dma_config_cbs(mp, nsamp, single);
    hw_dma_prepare_peripherals();

    stop_dma(DMA_CHAN_A);
    stop_dma(DMA_CHAN_B);
    stop_dma(DMA_CHAN_C);
    dg_hw_last_usec_start = 0;
    dg_hw_last_ready_us = 0;
    dg_hw_buf_event_seq = 0;

    start_dma(mp, DMA_CHAN_C, &dp->cbs[6], 0);
    start_dma(mp, DMA_CHAN_B, &dp->cbs[0], 0);
    start_dma(mp, DMA_CHAN_A, &dp->cbs[7], 0);
    hw_dma_channels_live = 1;

    if (verbose)
        fprintf(stderr, "HW DMA init: N=%d R=%u duty=%u tx=0x%08X single=%d\n",
                nsamp, sample_rate, dp->pwm_duty_cycle, dp->tx_word, single);
}

// Manage streaming output
void do_streaming(MEM_MAP *mp, char *vals, int maxlen, int nsamp)
{
    int n;

    if (!fifo_fd)
    {
        if ((fifo_fd = open_fifo_write(fifo_name)) > 0)
        {
            printf("Started streaming to FIFO '%s'\n", fifo_name);
            fifo_size = fifo_freespace(fifo_fd);
        }
    }
    if (fifo_fd)
    {
        if ((n=adc_stream_csv(mp, vals, maxlen, nsamp)) > 0)
        {
            if (!write_fifo(fifo_fd, vals, n))
            {
                printf("Stopped streaming\n");
                close(fifo_fd);
                fifo_fd = 0;
                usleep(100000);
            }
        }
        else
            usleep(10);
    }
}

// Start ADC data acquisition (LABSoft: PWM start only when -H DMA already running)
void adc_stream_start(void)
{
    if (hw_dma)
        hw_dma_update_pwm_duty(&vc_mem);
    start_pwm();
    if (hw_dma)
        hw_dma_sampling = 1;
}

/* Block-mode -H gather after adc_stream_wait() (no -W). */
static void hw_dma_offline_gather(MEM_MAP *mp, int nsamp)
{
    ADC_DMA_DATA *dp = mp->virt;
    uint32_t n, batch_seq = dg_batch_seq + 1;

    for (n = 0; n < 2; n++)
    {
        if (dp->states[n])
        {
            uint32_t ready_us = dg_usec_now();
            uint32_t fill_start = dp->usecs[n];
            uint32_t proc_t0, proc_us, batch_us = 0;
            const uint32_t *src = n ? (const uint32_t *)dp->rxd2 :
                                    (const uint32_t *)dp->rxd1;

            proc_t0 = dg_usec_now();
            hw_dma_copy_samples(rx_buff, src, nsamp);
            proc_us = dg_usec_now() - proc_t0;
            if (fill_start != 0 && ready_us >= fill_start)
                batch_us = ready_us - fill_start;
            hw_dma_emit_gather_capture(batch_seq, n, (uint32_t)nsamp,
                                       fill_start, ready_us, batch_us,
                                       proc_us, 0, rx_buff);
            if (gather_mode >= 2)
            {
                dg_emit_mode2_or_3((uint32_t)nsamp, batch_us,
                                   0, 0, 0, 0, 0, proc_us,
                                   0, 0, 0,
                                   ws_measure_achieved_rate((uint32_t)nsamp,
                                                            batch_us),
                                   fill_start, ready_us, n);
            }
            dp->states[n] = 0;
            break;
        }
    }
}

/*
 * -Q offline rate sweep.  For each rate the PWM pacing is programmed directly (the hw-max
 * clamp is bypassed on purpose, so the sweep can cross the limit), then SWEEP_REPS blocks are
 * captured with the same -H DMA chain the WebServer uses.  Three independent checks:
 *   oowin     : a 16-bit SPI half has bits set outside the expected 12-bit window
 *               (leading/trailing zeros of the ADS7883 frame).  Reported as a warning with an
 *               above/below breakdown: those bits are discarded by the decode, so they do not
 *               change the value; they show how marginal the bit alignment is.
 *   glitch    : a single sample far from the line through its neighbours (|x[i-1]-2x[i]+x[i+1]|
 *               above 64 + 8*median); needs a smooth input (sine/triangle/DC), not a square wave.
 *   rate      : measured block rate vs the rate the PWM should pace (> 5% off = chain stalled).
 */
#define SWEEP_REPS          5
#define SWEEP_RATE_TOL_PCT  5
#define SWEEP_GLITCH_MIN    64u
#define SWEEP_SKIP          2       /* ignore the first samples of each block */

static int sweep_cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

    return (x > y) - (x < y);
}

/* Bit 0 of the result: bits set ABOVE the 12-bit window; bit 1: bits set BELOW it.
 * Neither changes the decoded value by itself (decode keeps only the window), so these are an
 * alignment-quality indicator, not a hard failure. */
static int sweep_bad_half_s(uint16_t half, uint32_t s)
{
    int r = 0;

    if ((uint32_t)half & ~((1u << (12u + s)) - 1u) & 0xFFFFu)
        r |= 1;
    if ((uint32_t)half & (((1u << s) - 1u) & 0xFFFFu))
        r |= 2;
    return(r);
}

#define sweep_bad_half(h)   sweep_bad_half_s((h), adc_bit_shift)

#define SWEEP_NSHIFT        3       /* decode shifts tried by the shift scan: J = 0, 1, 2 */

/* First few glitches of a rate, so we can see WHERE they occur (value near mid-scale 2048?). */
#define SWEEP_EX_MAX    6
typedef struct { int ch; uint16_t prev, cur, next; } SWEEP_EX;
static SWEEP_EX sweep_ex[SWEEP_EX_MAX];
static int sweep_ex_n;

static uint32_t sweep_count_glitches(const uint16_t *v, int n, int ch)
{
    static uint32_t d2[MAX_SAMPS], srt[MAX_SAMPS];
    int i, m = 0;
    uint32_t thr, cnt = 0;

    if (n < 8)
        return(0);
    for (i = 1; i < n - 1; i++)
    {
        int32_t d = (int32_t)v[i-1] - 2 * (int32_t)v[i] + (int32_t)v[i+1];

        d2[m] = (uint32_t)(d < 0 ? -d : d);
        srt[m] = d2[m];
        m++;
    }
    qsort(srt, (size_t)m, sizeof(srt[0]), sweep_cmp_u32);
    thr = SWEEP_GLITCH_MIN + 8u * srt[m / 2];
    for (i = 0; i < m; i++)
    {
        /* count each glitch once: only its peak (one bad sample spreads over 3 d2 values) */
        if (d2[i] > thr && (i == 0 || d2[i] >= d2[i-1]) && (i == m - 1 || d2[i] > d2[i+1]))
        {
            if (ch && sweep_ex_n < SWEEP_EX_MAX)
            {
                /* d2[i] is centred on sample i+1 */
                sweep_ex[sweep_ex_n].ch = ch;
                sweep_ex[sweep_ex_n].prev = v[i];
                sweep_ex[sweep_ex_n].cur = v[i + 1];
                sweep_ex[sweep_ex_n].next = v[i + 2];
                sweep_ex_n++;
            }
            cnt++;
        }
    }
    return(cnt);
}

static void hw_rate_sweep(uint32_t start, uint32_t stop, uint32_t step)
{
    static uint16_t a1[MAX_SAMPS], a2[MAX_SAMPS];
    static uint32_t tot_score[2][SWEEP_NSHIFT];     /* shift scan score over the whole sweep */
    static uint64_t tot_sum[2][SWEEP_NSHIFT];       /* sum of decoded codes per channel and shift */
    static uint32_t tot_samples;                    /* samples scanned over the whole sweep */
    int nsamp = (sample_count >= 16) ? sample_count : 2000;
    uint64_t frame_ns = (spi_freq_actual > 0) ?
        (uint64_t)SPI_CLKS_PER_DUAL_SAMPLE * 1000000000ull / spi_freq_actual : 0;
    uint32_t pwm_freq_start = pwm_freq_set ? pwm_freq_hz : PWM_FREQ_DEFAULT;
    uint32_t r, last_paced = 0, clean_paced = 0, fail_paced = 0;
    int any_fail = 0, fails_in_row = 0;

    printf("\nRate sweep: SPI %u Hz (32-clock frame %u ns), shift %u, N=%d x %d blocks per rate\n",
           spi_freq_actual, (uint32_t)frame_ns, adc_bit_shift, nsamp, SWEEP_REPS);
    printf("Input must be a sine / triangle / DC (a square wave counts as glitches).\n");
    printf("%9s %9s %5s %9s %7s %9s %9s %4s  %s\n",
           "req_Hz", "paced_Hz", "pwm_f", "achieved", "rate%", "oowin1/2", "glitch1/2", "tmo",
           "result");

    for (r = start; r <= stop; r += step)
    {
        uint32_t paced, bad1 = 0, bad2 = 0, gl1 = 0, gl2 = 0, tmo = 0;
        uint32_t hi1 = 0, lo1 = 0, hi2 = 0, lo2 = 0;
        uint32_t scan_oo[2][SWEEP_NSHIFT] = {{0}}, scan_gl[2][SWEEP_NSHIFT] = {{0}};
        uint64_t scan_sum[2][SWEEP_NSHIFT] = {{0}};

        sweep_ex_n = 0;
        uint32_t ach_sum = 0, blocks = 0, ach;
        int32_t err_pct = 0;
        int rep, i, s, fail, dma_fail = 0;
        char why[64];

        if (!pwm_freq_set)
            pwm_freq_hz = pwm_freq_start;
        pwm_apply_sample_rate(r);
        paced = pwm_paced_rate_hz(pwm_freq_hz, pwm_range);
        if (paced == last_paced)
            continue;                       /* PWM can't make a different rate for this request */
        last_paced = paced;

        for (rep = 0; rep < SWEEP_REPS; rep++)
        {
            uint32_t batch_us = 0, block_rate = 0;
            int n = nsamp - SWEEP_SKIP;

            if (!test_hw_dma_block(&vc_mem, nsamp, &batch_us, NULL, NULL, &block_rate,
                                   NULL, NULL, NULL))
            {
                tmo++;
                continue;
            }
            ach_sum += block_rate;
            blocks++;
            for (i = 0; i < n; i++)
            {
                uint32_t raw = rx_buff[i + SWEEP_SKIP];

                int b1 = sweep_bad_half((uint16_t)(raw >> 16));
                int b2 = sweep_bad_half((uint16_t)(raw & 0xFFFFu));

                if (b1)
                    bad1++;
                if (b1 & 1)
                    hi1++;
                if (b1 & 2)
                    lo1++;
                if (b2)
                    bad2++;
                if (b2 & 1)
                    hi2++;
                if (b2 & 2)
                    lo2++;
                a1[i] = ADC1_RAW_VAL(raw);
                a2[i] = ADC2_RAW_VAL(raw);
            }
            gl1 += sweep_count_glitches(a1, n, 1);
            gl2 += sweep_count_glitches(a2, n, 2);

            /* Shift scan: decode the SAME capture with every shift, per channel, so one run per
             * SPI clock shows which -J is right for each ADC (wrong shifts give out-of-window
             * bits and huge glitches). */
            for (s = 0; s < SWEEP_NSHIFT; s++)
            {
                for (i = 0; i < n; i++)
                {
                    uint32_t raw = rx_buff[i + SWEEP_SKIP];
                    uint16_t h1 = (uint16_t)(raw >> 16), h2 = (uint16_t)(raw & 0xFFFFu);

                    if (sweep_bad_half_s(h1, (uint32_t)s))
                        scan_oo[0][s]++;
                    if (sweep_bad_half_s(h2, (uint32_t)s))
                        scan_oo[1][s]++;
                    a1[i] = (uint16_t)((h1 >> s) & 0x0FFFu);
                    a2[i] = (uint16_t)((h2 >> s) & 0x0FFFu);
                    scan_sum[0][s] += a1[i];
                    scan_sum[1][s] += a2[i];
                }
                scan_gl[0][s] += sweep_count_glitches(a1, n, 0);
                scan_gl[1][s] += sweep_count_glitches(a2, n, 0);
            }
        }

        tot_samples += blocks * (uint32_t)(nsamp - SWEEP_SKIP);
        ach = blocks ? ach_sum / blocks : 0;
        if (paced > 0 && ach > 0)
            err_pct = (int32_t)(((int64_t)ach - (int64_t)paced) * 100 / (int64_t)paced);

        why[0] = '\0';
        fail = 0;
        if (tmo)
        {
            strcat(why, " timeout");
            fail = dma_fail = 1;
        }
        if (gl1 + gl2)
        {
            strcat(why, " glitch");
            fail = 1;
        }
        if (blocks && (err_pct > SWEEP_RATE_TOL_PCT || err_pct < -SWEEP_RATE_TOL_PCT))
        {
            strcat(why, " rate");
            fail = dma_fail = 1;
        }

        printf("%9u %9u %5u %9u %6d%% %4u/%-4u %4u/%-4u %4u  %s%s\n",
               r, paced, pwm_freq_hz / 1000u, ach, (int)err_pct, bad1, bad2, gl1, gl2, tmo,
               fail ? "FAIL:" : ((bad1 + bad2) ? "ok (align warn)" : "ok"), why);
        if (bad1 + bad2)
            printf("%9s  out-of-window bits  ADC1: above=%u below=%u   ADC2: above=%u below=%u\n",
                   "", hi1, lo1, hi2, lo2);
        for (i = 0; i < sweep_ex_n; i++)
            printf("%9s  glitch ADC%d: %4u -> %4u -> %4u  (0x%03X 0x%03X 0x%03X)\n", "",
                   sweep_ex[i].ch, sweep_ex[i].prev, sweep_ex[i].cur, sweep_ex[i].next,
                   sweep_ex[i].prev, sweep_ex[i].cur, sweep_ex[i].next);
        {
            uint32_t nrate = blocks * (uint32_t)(nsamp - SWEEP_SKIP);
            int c;

            printf("%9s  shift scan, per J: outwin/glitch@mean-code\n", "");
            for (c = 0; c < 2; c++)
            {
                printf("%9s    ADC%d:", "", c + 1);
                for (s = 0; s < SWEEP_NSHIFT; s++)
                    printf("  J%d=%u/%u@%u", s, scan_oo[c][s], scan_gl[c][s],
                           nrate ? (uint32_t)(scan_sum[c][s] / nrate) : 0u);
                printf("\n");
            }
        }
        fflush(stdout);
        for (i = 0; i < 2; i++)
            for (s = 0; s < SWEEP_NSHIFT; s++)
            {
                tot_score[i][s] += scan_oo[i][s] + 100u * scan_gl[i][s];
                tot_sum[i][s] += scan_sum[i][s];
            }

        /* The rate limit is about the DMA chain (timeouts / rate error).  Glitches are
         * statistical and are judged separately, so they must not set the -X suggestion. */
        if (dma_fail)
        {
            if (!any_fail)
            {
                any_fail = 1;
                fail_paced = paced;
            }
        }
        else if (!any_fail)
            clean_paced = paced;

        /* glitches are statistical, so keep sweeping; only a frozen chain (timeouts) stops it */
        if (tmo)
        {
            if (++fails_in_row >= 2)
            {
                printf("Two rates in a row timed out (chain frozen), stopping the sweep.\n");
                break;
            }
        }
        else
            fails_in_row = 0;
    }

    printf("\nSummary (SPI %u Hz):\n", spi_freq_actual);
    {
        int ch, sh, best[2] = {-1, -1};
        uint32_t mean[2][SWEEP_NSHIFT];

        /* A shift can look "clean" on a constant input and still be wrong by a factor of 2
         * (the value is just halved or doubled).  The inputs here are centred on 2.5 V, so the
         * mean decoded code must be near mid-scale (2048); shifts far from it are rejected. */
        for (ch = 0; ch < 2; ch++)
        {
            for (sh = 0; sh < SWEEP_NSHIFT; sh++)
            {
                mean[ch][sh] = tot_samples ? (uint32_t)(tot_sum[ch][sh] / tot_samples) : 0u;
                if (mean[ch][sh] < 1536u || mean[ch][sh] > 2560u)
                    continue;
                if (best[ch] < 0 || tot_score[ch][sh] < tot_score[ch][best[ch]])
                    best[ch] = sh;
            }
        }
        printf("  Decode shift scan (score = out-of-window samples + 100 x glitches, lower is "
               "better; mean must be near 2048 for a 2.5 V-centred input):\n");
        for (ch = 0; ch < 2; ch++)
        {
            printf("    ADC%d:", ch + 1);
            for (sh = 0; sh < SWEEP_NSHIFT; sh++)
                printf("  J%d score=%u mean=%u", sh, tot_score[ch][sh], mean[ch][sh]);
            if (best[ch] < 0)
            {
                printf("  -> no shift gives a mid-scale mean (not decodable at this clock)\n");
                best[ch] = 0;
            }
            else
                printf("  -> best J=%d%s\n", best[ch],
                       tot_score[ch][best[ch]] > tot_samples / 4u ?
                           "  (but it is not clean)" : "");
        }
        if (best[0] != best[1])
            printf("  NOTE: ADC1 and ADC2 need different shifts; the server uses one shift for both "
                   "(-J %u now).\n", adc_bit_shift);
        else if ((uint32_t)best[0] != adc_bit_shift)
            printf("  NOTE: both ADCs prefer J=%d but this run used -J %u.\n", best[0], adc_bit_shift);
    }
    if (!any_fail)
    {
        printf("  No DMA failure (timeout / rate error) up to %u Hz paced.  Raise <stop> to find "
               "the limit.\n", clean_paced);
    }
    else if (clean_paced == 0)
    {
        printf("  The first rate already stalled the DMA chain (timeout or rate error).\n");
    }
    else
    {
        int64_t hi = (int64_t)(1000000000ull / clean_paced) - (int64_t)frame_ns;
        int64_t lo = (int64_t)(1000000000ull / fail_paced) - (int64_t)frame_ns;

        if (hi < 0)
            hi = 0;
        if (lo < 0)
            lo = 0;
        printf("  Highest clean rate: %u Hz.  First failing rate: %u Hz.\n", clean_paced, fail_paced);
        printf("  Any -X from %d to %d ns makes the max exactly %u Hz (now -X %u -> max %u Hz).\n",
               (int)lo + 1, (int)hi, clean_paced, hw_overhead_ns, hw_max_sample_rate);
        printf("  Suggested: -X %d  (midpoint).  Keep a margin: the limit drifts with power and "
               "temperature.\n", (int)((lo + hi) / 2));
    }
}

// Wait until a (single) DMA cycle is complete
void adc_stream_wait(void)
{
    ADC_DMA_DATA *dp = vc_mem.virt;
    int n = 200000;

    if (hw_dma)
    {
        while (--n > 0 && !dp->states[0] && !dp->states[1])
            usleep(10);
        if (n <= 0)
            fprintf(stderr, "Hardware DMA wait timeout\n");
        if (dp->states[0] && dp->usecs[0] == 0)
            dp->usecs[0] = dg_usec_now();
        if (dp->states[1] && dp->usecs[1] == 0)
            dp->usecs[1] = dg_usec_now();
    }
    else
        dma_wait(DMA_CHAN_B);
}

// Stop ADC data acquisition (-H: PWM stop only; DMA channels keep running)
void adc_stream_stop(void)
{
    adc_pwm_hybrid_pace_stop();
    stop_pwm();
    hw_dma_sampling = 0;
    if (!hw_dma)
    {
        stop_dma(DMA_CHAN_A);
        stop_dma(DMA_CHAN_B);
        stop_dma(DMA_CHAN_C);
        hw_dma_channels_live = 0;
    }
}

// Fetch samples from ADC buffer and push as binary websocket batch
int adc_stream_ws(MEM_MAP *mp, int nsamp)
{
    ADC_DMA_DATA *dp=mp->virt;
    uint32_t n, usec;
    static uint32_t hw_batch_t0;

    for (n=0; n<2; n++)
    {
        if (dp->states[n])
        {
            uint32_t block_start = samp_total;
            uint32_t t0_rel;
            uint32_t ready_us = dg_usec_now();
            uint32_t batch_us = hw_batch_t0 ? ready_us - hw_batch_t0 : 0;
            uint32_t proc_t0, proc_us;
            const uint32_t *src = n ? (const uint32_t *)dp->rxd2 : (const uint32_t *)dp->rxd1;
            int overrun_flag = dp->states[n^1] ? 1 : 0;
            uint32_t batch_seq = dg_batch_seq + 1;

            samp_total += nsamp;
            proc_t0 = dg_usec_now();
            hw_dma_copy_samples(rx_buff, src, (int)nsamp);
            proc_us = dg_usec_now() - proc_t0;
            usec = dp->usecs[n];
            if (usec == 0)
                usec = ready_us;
            if (usec_start == 0)
                usec_start = usec;
            t0_rel = usec - usec_start;

            if (batch_us == 0 && sample_rate > 0)
                batch_us = (uint32_t)((uint64_t)nsamp * 1000000ull / sample_rate);
            ws_achieved_rate = ws_measure_achieved_rate(nsamp, batch_us);
            hw_batch_t0 = ready_us;

            if (dp->states[n^1])
            {
                dp->states[0] = dp->states[1] = 0;
                overrun_total++;
                break;
            }
            dp->states[n] = 0;
            if (verbose && hw_dma && block_start == 0)
            {
                uint32_t r0 = rx_buff[0];
                fprintf(stderr, "HW DMA first buffer: raw[0]=0x%08X ADC1=%u ADC2=%u (after bswap)\n",
                        r0, ADC1_RAW_VAL(r0), ADC2_RAW_VAL(r0));
            }
            if (verbose)
            {
                if (ws_achieved_rate > 0 && sample_rate > 0)
                {
                    int32_t err_pct = (int32_t)ws_achieved_rate - (int32_t)sample_rate;
                    if (err_pct < 0)
                        err_pct = -err_pct;
                    if ((uint32_t)err_pct * 100u > sample_rate * 2u)
                        fprintf(stderr, "Note: achieved %u Hz differs from applied %u Hz (batch_us=%u)\n",
                                ws_achieved_rate, sample_rate, batch_us);
                }
                fprintf(stderr, "Batch: count=%u applied=%u achieved=%u batch_us=%u\n",
                        nsamp, sample_rate, ws_achieved_rate, batch_us);
            }

            if (gather_mode)
                hw_dma_emit_gather_capture(batch_seq, n, (uint32_t)nsamp, usec, ready_us,
                                           batch_us, proc_us, overrun_flag, rx_buff);
            ws_publish_batch(rx_buff, nsamp, t0_rel, sample_rate);
            if (gather_mode >= 2)
                dg_emit_mode2_or_3(nsamp, batch_us, 0, 0, 0, 0, 0, proc_us,
                                   dg_last_publish_us, dg_last_frame_bytes,
                                   dg_last_publish_seq, ws_achieved_rate,
                                   usec, ready_us, n);
            if (ws_print)
                ws_print_batch(rx_buff, NULL, nsamp, t0_rel, sample_rate, block_start);
            return 1;
        }
    }
    return 0;
}

// Fetch samples using single-sample SPI and push as websocket batch
int adc_stream_ws_single(int nsamp)
{
    uint32_t i;
    uint32_t t0 = 0;
    uint32_t batch_t0, batch_t1, batch_us;
    uint32_t block_start = samp_total;
    uint64_t spi_sum = 0, pack_sum = 0, sleep_sum = 0;
    uint32_t spi_min = 0xFFFFFFFFu, spi_max = 0;
    uint32_t batch_seq = dg_batch_seq + 1;

    batch_t0 = dg_usec_now();
    for (i = 0; i < (uint32_t)nsamp; i++)
    {
        uint32_t t_spi0, t_spi1, t_pack0, t_pack1, spi_us, pack_us, sleep_us = 0;
        uint16_t adc1_val, adc2_val;
        uint32_t raw;

        dg_mode1_iter_mark(i);
        t_spi0 = dg_usec_now();
        adc_get_dual_sample(&adc1_val, &adc2_val);
        t_spi1 = dg_usec_now();
        spi_us = t_spi1 - t_spi0;

        t_pack0 = dg_usec_now();
        raw = ((uint32_t)(adc1_val << 2) << 16) | ((uint32_t)(adc2_val << 2) & 0xFFFF);
        rx_buff[i] = raw;
        t_pack1 = dg_usec_now();
        pack_us = t_pack1 - t_pack0;

        ws_exec_times[i] = spi_us;

        if (sample_rate > 0)
        {
            uint32_t target_us = 1000000 / sample_rate;
            uint32_t elapsed = spi_us + pack_us;

            if (elapsed < target_us)
            {
                uint32_t t_sleep0 = dg_usec_now();
                usleep(target_us - elapsed);
                sleep_us = dg_usec_now() - t_sleep0;
            }
        }

        spi_sum += spi_us;
        pack_sum += pack_us;
        sleep_sum += sleep_us;
        if (spi_us < spi_min)
            spi_min = spi_us;
        if (spi_us > spi_max)
            spi_max = spi_us;

        if (i == 0)
            t0 = t_spi0;

        if (gather_mode == 1)
            dg_mode1_store(i, spi_us, pack_us, sleep_us, adc1_val, adc2_val);
    }
    batch_t1 = dg_usec_now();
    batch_us = batch_t1 - batch_t0;

    if (gather_mode == 1)
        dg_emit_mode1_flush(batch_seq, DG_CAP_SINGLE, (uint32_t)nsamp, batch_us);

    ws_achieved_rate = ws_measure_achieved_rate(nsamp, batch_us);
    if (verbose)
    {
        if (ws_achieved_rate > 0 && sample_rate > 0)
        {
            int32_t err_pct = (int32_t)ws_achieved_rate - (int32_t)sample_rate;
            if (err_pct < 0)
                err_pct = -err_pct;
            if ((uint32_t)err_pct * 100u > sample_rate * 2u)
                fprintf(stderr, "Note: achieved %u Hz differs from applied %u Hz (batch_us=%u)\n",
                        ws_achieved_rate, sample_rate, batch_us);
        }
        fprintf(stderr, "Batch: count=%u applied=%u achieved=%u batch_us=%u\n",
                nsamp, sample_rate, ws_achieved_rate, batch_us);
    }

    if (usec_start == 0)
        usec_start = t0;

    samp_total += nsamp;

    {
        uint32_t t0_rel = t0 - usec_start;
        ws_publish_batch(rx_buff, nsamp, t0_rel, sample_rate);
        dg_emit_mode2_or_3(nsamp, batch_us, spi_sum, pack_sum, sleep_sum,
                           spi_min, spi_max, 0, dg_last_publish_us,
                           dg_last_frame_bytes, dg_last_publish_seq,
                           ws_achieved_rate, 0, 0, 0);
        if (ws_print)
            ws_print_batch(rx_buff, ws_exec_times, nsamp, t0_rel, sample_rate, block_start);
    }

    return 1;
}

// Fetch samples via per-sample SPI DMA and push as websocket batch
int adc_stream_ws_dma(MEM_MAP *mp, int nsamp)
{
    ADC_DMA_DATA *dp = mp->virt;
    uint32_t block_start = samp_total;
    uint32_t t0_rel;
    uint32_t usec;
    uint32_t batch_t0, batch_t1, batch_us;
    uint32_t proc_t0, proc_us = 0;

    batch_t0 = dg_usec_now();
    adc_dma_capture_paced(mp, nsamp);
    batch_t1 = dg_usec_now();
    batch_us = batch_t1 - batch_t0;

    proc_t0 = dg_usec_now();
    samp_total += nsamp;
    memcpy(rx_buff, (void *)dp->rxd1, nsamp * 4);
    proc_us = dg_usec_now() - proc_t0;
    usec = dp->usecs[0];
    dp->states[0] = 0;

    ws_achieved_rate = ws_measure_achieved_rate(nsamp, batch_us);
    if (verbose)
    {
        if (ws_achieved_rate > 0 && sample_rate > 0)
        {
            int32_t err_pct = (int32_t)ws_achieved_rate - (int32_t)sample_rate;
            if (err_pct < 0)
                err_pct = -err_pct;
            if ((uint32_t)err_pct * 100u > sample_rate * 2u)
                fprintf(stderr, "Note: achieved %u Hz differs from applied %u Hz (batch_us=%u)\n",
                        ws_achieved_rate, sample_rate, batch_us);
        }
        fprintf(stderr, "Batch: count=%u applied=%u achieved=%u batch_us=%u\n",
                nsamp, sample_rate, ws_achieved_rate, batch_us);
    }

    if (usec_start == 0)
        usec_start = usec;
    t0_rel = usec - usec_start;
    ws_publish_batch(rx_buff, nsamp, t0_rel, sample_rate);
    dg_emit_mode2_or_3(nsamp, batch_us, dg_paced_spi_sum, dg_paced_pack_sum,
                       dg_paced_sleep_sum, dg_paced_spi_min, dg_paced_spi_max,
                       proc_us, dg_last_publish_us, dg_last_frame_bytes,
                       dg_last_publish_seq, ws_achieved_rate, 0, 0, 0);
    if (ws_print)
        ws_print_batch(rx_buff, NULL, nsamp, t0_rel, sample_rate, block_start);
    return 1;
}

// Fetch samples via PWM hardware pacing + polled SPI; push as websocket batch
int adc_stream_ws_pwm_hybrid(MEM_MAP *mp, int nsamp)
{
    ADC_DMA_DATA *dp = mp->virt;
    uint32_t block_start = samp_total;
    uint32_t t0_rel;
    uint32_t usec;
    uint32_t batch_t0, batch_t1, batch_us;
    uint32_t proc_t0, proc_us = 0;

    batch_t0 = dg_usec_now();
    adc_pwm_hybrid_capture(mp, nsamp);
    batch_t1 = dg_usec_now();
    batch_us = batch_t1 - batch_t0;

    proc_t0 = dg_usec_now();
    samp_total += nsamp;
    memcpy(rx_buff, (void *)dp->rxd1, nsamp * 4);
    proc_us = dg_usec_now() - proc_t0;
    usec = dp->usecs[0];
    dp->states[0] = 0;

    ws_achieved_rate = ws_measure_achieved_rate(nsamp, batch_us);
    if (verbose)
    {
        if (ws_achieved_rate > 0 && sample_rate > 0)
        {
            int32_t err_pct = (int32_t)ws_achieved_rate - (int32_t)sample_rate;
            if (err_pct < 0)
                err_pct = -err_pct;
            if ((uint32_t)err_pct * 100u > sample_rate * 2u)
                fprintf(stderr, "Note: achieved %u Hz differs from applied %u Hz (batch_us=%u)\n",
                        ws_achieved_rate, sample_rate, batch_us);
        }
        fprintf(stderr, "Batch: count=%u applied=%u achieved=%u batch_us=%u (PWM-hybrid)\n",
                nsamp, sample_rate, ws_achieved_rate, batch_us);
    }

    if (usec_start == 0)
        usec_start = usec;
    t0_rel = usec - usec_start;
    ws_publish_batch(rx_buff, nsamp, t0_rel, sample_rate);
    dg_emit_mode2_or_3(nsamp, batch_us, dg_paced_spi_sum, dg_paced_pack_sum,
                       dg_paced_sleep_sum, dg_paced_spi_min, dg_paced_spi_max,
                       proc_us, dg_last_publish_us, dg_last_frame_bytes,
                       dg_last_publish_seq, ws_achieved_rate, 0, 0, 0);
    if (ws_print)
        ws_print_batch(rx_buff, NULL, nsamp, t0_rel, sample_rate, block_start);
    return 1;
}

// Fetch samples from ADC buffer, return comma-delimited values for both ADCs
// Format: ADC1_RAW, ADC1_BINARY, ADC1_VOLTAGE, ADC2_RAW, ADC2_BINARY, ADC2_VOLTAGE, TIME_us
int adc_stream_csv(MEM_MAP *mp, char *vals, int maxlen, int nsamp)
{
    ADC_DMA_DATA *dp=mp->virt;
    uint32_t i, n, usec, slen=0;
    for (n=0; n<2 && slen==0; n++)
    {
        if (dp->states[n])
        {
            samp_total += nsamp;
            hw_dma_copy_samples(rx_buff, n ? (const uint32_t *)dp->rxd2 : (const uint32_t *)dp->rxd1,
                                (int)nsamp);
            usec = dp->usecs[n];
            if (usec == 0)
                usec = dg_usec_now();
            if (dp->states[n^1])
            {
                dp->states[0] = dp->states[1] = 0;
                overrun_total++;
                break;
            }
            dp->states[n] = 0;
            if (usec_start == 0)
                usec_start = usec;
            if (!lockstep || fifo_freespace(fifo_fd)>=fifo_size)
            {
                for (i=0; i<nsamp && slen+120<maxlen; i++)
                {
                    uint32_t raw = rx_buff[i];
                    uint16_t adc1_raw = ADC1_RAW_VAL(raw);
                    uint16_t adc2_raw = ADC2_RAW_VAL(raw);
                    
                    // Calculate per-sample time offset (microseconds from start)
                    uint32_t sample_time = (usec - usec_start) + (i * 1000000 / sample_rate);
                    
                    // Convert to 12-bit binary string
                    char adc1_bin[13], adc2_bin[13];
                    for (int b = 11; b >= 0; b--) {
                        adc1_bin[11-b] = (adc1_raw & (1 << b)) ? '1' : '0';
                        adc2_bin[11-b] = (adc2_raw & (1 << b)) ? '1' : '0';
                    }
                    adc1_bin[12] = '\0';
                    adc2_bin[12] = '\0';
                    
                    // Output: ADC1_RAW, ADC1_BINARY, ADC1_VOLTAGE, ADC2_RAW, ADC2_BINARY, ADC2_VOLTAGE, TIME_us
                    slen += sprintf(&vals[slen], "%u,   %s,   %4.3f,   %u,   %s,   %4.3f,   %u\n", 
                        adc1_raw,
                        adc1_bin,
                        ADC_VOLTAGE(adc1_raw),
                        adc2_raw,
                        adc2_bin,
                        ADC_VOLTAGE(adc2_raw),
                        sample_time);
                }
                if (verbose)
                {
                    for (int i=0; i<nsamp*4; i++)
                        printf("%02X ", *(((uint8_t *)rx_buff)+i));
                    printf("\n");
                }
            }
        }
    }
    vals[slen] = 0;
    return(slen);
}

// Test of SPI write cycles
// Redundant code, kept in as an explanation of SPI data length
int spi_tx_test(MEM_MAP *mp, uint16_t *buff, int nsamp)
{
    uint32_t n, a=0;

    nsamp = 8;
    *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR;
#if 1
    // Write data length to DLEN reg (with ACT clear)
    for (n=0; n<nsamp; n++)
    {
        *REG32(spi_regs, SPI_DLEN) = 2;
        *REG32(spi_regs, SPI_CS) = SPI_TFR_ACT | SPI_AUTO_CS | SPI_DMA_EN | SPI_FIFO_CLR;
        *REG32(spi_regs, SPI_FIFO) = n;
        usleep(5);
        a += *REG32(spi_regs, SPI_FIFO);
        // *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR; // Not needed, as ACT is already clear
    }
#else
    // Write data length to FIFO (with ACT set)
    *REG32(spi_regs, SPI_CS) = SPI_TFR_ACT | SPI_AUTO_CS | SPI_DMA_EN | SPI_FIFO_CLR;
    for (n=0; n<nsamp; n++)
    {
        *REG32(spi_regs, SPI_FIFO) = (2<<16) | SPI_TFR_ACT | SPI_FIFO_CLR;
        *REG32(spi_regs, SPI_FIFO) = n;
        usleep(5);
        a += *REG32(spi_regs, SPI_FIFO);
        // *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR; // Clearing ACT would disrupt comms
    }
#endif
    return(0);
}

// Wait until DMA is complete
void dma_wait(int chan)
{
    int n = 10000;

    do {
        usleep(10);
    } while (dma_transfer_len(chan) && --n);
    if (n == 0)
        printf("DMA transfer timeout\n");
}

// Create a FIFO (named pipe)
int create_fifo(char *fname)
{
    int ok=0;

    umask(0);
    if (mkfifo(fname, S_IRUSR|S_IWUSR|S_IRGRP|S_IROTH) < 0 && errno != EEXIST)
        printf("Can't open FIFO '%s'\n", fname);
    else
        ok = 1;
    return(ok);
}

// Open a FIFO for writing, return 0 if there is no reader
int open_fifo_write(char *fname)
{
    int f = open(fname, O_WRONLY | O_NONBLOCK);

    return(f == -1 ? 0 : f);
}

// Write to FIFO, return 0 if no reader
int write_fifo(int fd, void *data, int dlen)
{
    struct pollfd pollfd = {fd, POLLOUT, 0};

    poll(&pollfd, 1, 0);
    if (pollfd.revents&POLLOUT && !(pollfd.revents&POLLERR))
        return(fd ? write(fd, data, dlen) : 0);
    return(0);
}

// Return the free space in FIFO
uint32_t fifo_freespace(int fd)
{
    return(fcntl(fd, F_GETPIPE_SZ));
}

// Remove the FIFO
void destroy_fifo(char *fname, int fd)
{
    if (fd > 0)
        close(fd);
    unlink(fname);
}

// Initialise SPI0, given desired clock freq; return actual value (<= hz, >= MIN)
int init_spi(int hz)
{
    int f, div;
    int spi_max = (int)rpi_spi_theoretical_max_hz();

    if (hz < (int)MIN_SPI_FREQ_HZ)
        hz = (int)MIN_SPI_FREQ_HZ;
    if (hz > spi_max)
        hz = spi_max;

    gpio_set(SPI0_CE0_PIN, GPIO_ALT0, GPIO_NOPULL);
    /* GPIO7 (SPI0 CE1) is the Digital Circuit Checker BUFFER_OE: never switch it to ALT0. */
    gpio_set(SPI0_MISO_PIN, GPIO_ALT0, GPIO_PULLUP);
    gpio_set(SPI0_MOSI_PIN, GPIO_ALT0, GPIO_NOPULL);
    gpio_set(SPI0_SCLK_PIN, GPIO_ALT0, GPIO_NOPULL);

    div = (SPI_CLOCK_HZ / hz + 1) & ~1;
    if (div < 2)
        div = 2;
    f = SPI_CLOCK_HZ / div;
    while (div < 65534 && f > hz)
    {
        div += 2;
        f = SPI_CLOCK_HZ / div;
    }
    *REG32(spi_regs, SPI_CS) = 0x30;
    *REG32(spi_regs, SPI_CLK) = div;
    return(f);
}

// Clear SPI FIFOs
void spi_clear(void)
{
    *REG32(spi_regs, SPI_CS) = SPI_FIFO_CLR;
}

// Set / clear SPI chip select
void spi_cs(int set)
{
    uint32_t csval = *REG32(spi_regs, SPI_CS);

    *REG32(spi_regs, SPI_CS) = set ? csval | 0x80 : csval & ~0x80;
}

// Transfer SPI bytes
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

// Leave SPI DMA mode so polled byte transfers work again
void spi_reset_polled(void)
{
    stop_pwm();
    stop_dma(DMA_CHAN_A);
    stop_dma(DMA_CHAN_B);
    stop_dma(DMA_CHAN_C);
    hw_dma_channels_live = 0;
    hw_dma_sampling = 0;
    spi_disable();
}

// Display SPI registers
void disp_spi(void)
{
    volatile uint32_t *p=REG32(spi_regs, SPI_CS);
    int i=0;

    while (spi_regstrs[i][0])
        printf("%-4s %08X ", spi_regstrs[i++], *p++);
    printf("\n");
}

// Display buffer information
void disp_buffer_info(int nsamp)
{
    printf("\n=== Buffer Information ===\n");
    printf("MAX_SAMPS:        %d samples\n", MAX_SAMPS);
    printf("SAMP_SIZE:        %d bytes per sample\n", SAMP_SIZE);
    printf("BUFF_LEN:         %d bytes (%d KB)\n", BUFF_LEN, BUFF_LEN / 1024);
    printf("MAX_BUFFS:        %d (ping-pong buffers)\n", MAX_BUFFS);
    printf("VC_MEM_SIZE:      %d bytes (%d KB)\n", VC_MEM_SIZE, VC_MEM_SIZE / 1024);
    printf("STREAM_BUFFLEN:   %d bytes\n", STREAM_BUFFLEN);
    printf("rx_buff size:     %u bytes\n", (unsigned int)sizeof(rx_buff));
    printf("stream_buff size: %u bytes\n", (unsigned int)sizeof(stream_buff));
    if (nsamp > 0)
    {
        printf("Current samples:  %d\n", nsamp);
        printf("Current buffer:   %d bytes\n", nsamp * SAMP_SIZE);
    }
    if (fifo_fd > 0)
    {
        printf("FIFO free space:  %u bytes\n", fifo_freespace(fifo_fd));
        printf("FIFO total size:  %u bytes\n", fifo_size);
    }
    printf("==========================\n\n");
}

// EOF

