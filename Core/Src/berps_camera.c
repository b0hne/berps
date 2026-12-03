/**
 * @file berps_camera.c
 * @brief OV5640 SCCB bring-up: I2C2 by hand, chip-ID probe. See the header
 *        for the wiring map and the module's isolation rules.
 *
 * SCCB is close enough to I2C that the OV5640 tolerates a standard
 * repeated-start register read; ST's own BSP driver uses HAL_I2C_Mem_Read
 * with 16-bit register addresses, and this module follows that precedent.
 *
 * The I2C kernel clock is switched to HSI16 so the timing register can use
 * the reference-manual table value for 16 MHz / 100 kHz (0x30420F13)
 * instead of a CubeMX-derived constant for the 54 MHz APB1 clock -- one
 * well-known number over one computed one.
 *
 * Bench capture (BERPS_CAMERA_BENCH=1): after a successful probe,
 * berps_camera_init() sets the sensor up with ST's register tables
 * (berps_ov5640_regs.h), counts the activity on every DCMI pin, and grabs two
 * QQVGA RGB565 frames by DCMI and DMA2 Stream1 -- the colour-bar test
 * pattern, then the live image. Results land in g_cam_diag and g_cam_frame
 * for an SWD readout; nothing is printed.
 *
 * The stream (default): the sensor is switched to 1920x1080 JPEG, compression
 * mode 3 with PCLK gated under HREF (clock edges only inside lines), and
 * its VSYNC pad is taken under register control so the DCMI, in continuous
 * mode, sees exactly one frame start and then an endless frame: no frame
 * events, hence none of the DCMI's end-of-frame word padding and no bytes
 * dropped around a sync edge; the byte stream is the sensor's JPEG stream,
 * byte for byte. DMA2 Stream1 in double-buffer mode deposits it in a ring of
 * datagram buffers (two targets = the next two slots), so every completed
 * transfer is one ready BERPS packet payload and no frame buffer exists. The
 * receiver splits the stream at the JPEG markers (SOI, EOI). The chunk header
 * carries a running counter and a gap flag for the first chunk after a halt.
 * When the ring runs short (the sender is slower than the sensor) the stream
 * halts at once; a small camera task restarts it (DMA re-armed, one software
 * VSYNC edge over SCCB) once the sender has released room: congestion costs
 * the frames that fell into the gap.
 */
#include "berps_camera.h"

#include <stddef.h> /* NULL, both builds */

#if BERPS_CAMERA

#include <string.h>

#include "main.h" /* HAL */
#include "FreeRTOS.h"
#include "task.h"
#include "cmsis_os.h"
#include "berps_ov5640_regs.h"
#include "berps_protocol.h" /* berps_uid_key */

#ifndef BERPS_CAM_PCKPOL
#define BERPS_CAM_PCKPOL 1 /* DCMI pixel clock edge: 1 = rising, 0 = falling */
#endif
#ifndef BERPS_CAMERA_BENCH
#define BERPS_CAMERA_BENCH 0 /* 1 = the RGB565 wiring bench instead of the stream */
#endif
#ifndef BERPS_CAM_RES_720P
#define BERPS_CAM_RES_720P 1 /* 1 = g_ov5640_jpeg_720p (1280x720/30) instead of the 1080p/15 table */
#endif

#define OV5640_SCCB_ADDR 0x78U   /* 8-bit write address (0x3C << 1) */
#define OV5640_REG_CHIP_ID_H 0x300AU
#define OV5640_REG_CHIP_ID_L 0x300BU
#define OV5640_CHIP_ID 0x5640U
#define OV5640_REG_SYS_CTRL0 0x3008U     /* bit 7 = software reset */
#define OV5640_REG_PRE_ISP_TEST 0x503DU  /* bit 7 = colour-bar test pattern */
#define OV5640_REG_PAD_SELECT01 0x301DU  /* bit 6 = VSYNC pad from register, not the data path */
#define OV5640_REG_PAD_VALUE01 0x301AU   /* bit 6 = VSYNC pad value when register-controlled */
#define OV5640_PAD_VSYNC 0x40U
#define OV5640_COLOR_BAR_ON 0x80U

/* RM0410 table "I2C_TIMINGR" example: 16 MHz kernel clock, 100 kHz,
   analog filter on: PRESC=3, SCLDEL=4, SDADEL=2, SCLH=0x0F, SCLL=0x13. */
#define BERPS_CAM_I2C_TIMING 0x30420F13U

/* Bench frame: QQVGA RGB565, the largest frame that fits the ~40 KB left
   free in .dma_nc above the TX payload ring (see the linker script). */
#define BERPS_CAM_W 160U
#define BERPS_CAM_H 120U
#define BERPS_CAM_FRAME_BYTES (BERPS_CAM_W * BERPS_CAM_H * 2U)
#define BERPS_CAM_FRAME_WORDS (BERPS_CAM_FRAME_BYTES / 4U)

#define BERPS_CAM_DIAG_MAGIC 0xCA3E0001U
#define BERPS_CAM_PINS 11U
#define BERPS_CAM_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#if BERPS_CAMERA_BENCH
/** One capture attempt, as read back over SWD. */
typedef struct
{
    uint32_t ok;   /* 1 = DCMI frame event seen before the timeout */
    uint32_t ms;   /* CAPTURE set to frame event (or to the timeout) */
    uint32_t ris;  /* DCMI_RIS at the end: FRAME, OVR, ERR, VSYNC, LINE */
    uint32_t ndtr; /* DMA words still owed; 0 = buffer exactly filled */
    uint32_t lisr; /* DMA2_LISR at the end (stream 1 flags in bits 6-11) */
} berps_cam_shot_t;

/** Bench diagnostics, read back over SWD (no print path needed). */
typedef struct
{
    uint32_t magic;                    /* BERPS_CAM_DIAG_MAGIC once started */
    uint32_t stage;                    /* last stage reached, 1..5 */
    uint32_t i2c_errors;               /* failed SCCB writes in the setup */
    uint32_t census_samples;           /* GPIO samples in the pin census */
    uint32_t toggles[BERPS_CAM_PINS];  /* D0..D7, PCLK, HSYNC, VSYNC */
    berps_cam_shot_t shot[2];          /* [0] colour bar, [1] live image */
    uint16_t bar_line[BERPS_CAM_W];    /* middle line of the colour bars */
} berps_cam_diag_t;

/** One DCMI pin for the activity census: GPIO port and bit. */
typedef struct
{
    GPIO_TypeDef *port;
    uint32_t bit;
} berps_cam_pin_t;

static berps_cam_diag_t g_cam_diag;

/* The frame lives in the DMA-coherent section (MPU region 1, non-cacheable),
   so neither the DMA nor an SWD readout ever meets a stale cache line. */
static uint32_t g_cam_frame[BERPS_CAM_FRAME_WORDS]
    __attribute__((section(".dma_nc"), aligned(32)));
#endif /* BERPS_CAMERA_BENCH */

/* Sensor register snapshot after init, for the SWD readout (both builds):
   {reg, value} pairs of the registers that decide the output format. */
static const uint16_t g_cam_snap_regs[16] = {0x3008U, 0x3002U, 0x3006U, 0x3808U, 0x3809U, 0x380AU, 0x380BU, 0x3821U,
                                             0x5001U, 0x4713U, 0x301DU, 0x301AU, 0x4300U, 0x501FU, 0x503DU, 0x3017U};
static volatile uint16_t g_cam_snap[16];

static I2C_HandleTypeDef g_cam_i2c;
static bool g_cam_i2c_up = false;
static uint16_t g_cam_chip_id = 0;
static uint32_t g_cam_i2c_errors = 0; /* failed SCCB writes, both builds */

/* ---- the JPEG chunk stream ---------------------------------------------- */

/* Ring of datagram buffers at the bottom of SRAM1: 0x20020000-0x2003FFC0,
   89 x 1472 = 131,008 bytes. Nothing else lives there (.bss ends in DTCM
   below 0x20020000, the lwIP heap sits at 0x20048000, .dma_nc at 0x20050000),
   and MPU region 2, configured below, makes it Normal non-cacheable like
   region 1, so the DCMI DMA, the CPU and the ETH DMA all see the same bytes.
   A fixed address rather than a linker section keeps the fleet's linker
   script untouched; the two asserts pin the range. */
#define BERPS_CAM_RING_BASE 0x20020000UL
/* Slots of the ring; a build knob since 12-01. 89 is the original ring inside
   its own 128 KB. 108 also takes the 32 KB directly above (0x20040000 to
   0x20047FFF: unused, below the lwIP heap at 0x20048000, and under MPU region 1
   of MPU_Config(), which has the attributes of region 7 below: Normal,
   shareable, not cacheable, not bufferable). Usable chunks = slots - 2 - the
   reserve: 70 with 89 slots, 89 with 108. */
#ifndef BERPS_CAM_SLOTS
#define BERPS_CAM_SLOTS 89U
#endif
#define BERPS_CAM_RING_SIZE ((BERPS_CAM_SLOTS <= 89U) ? 0x20000UL : 0x28000UL)
_Static_assert(BERPS_CAM_RING_BASE + BERPS_CAM_SLOTS * BERPS_CAM_DGRAM <= 0x20048000UL,
               "camera ring reaches the lwIP heap at 0x20048000");
_Static_assert(BERPS_CAM_SLOTS * BERPS_CAM_DGRAM <= BERPS_CAM_RING_SIZE,
               "camera ring overflows its 128 KB MPU region");
_Static_assert(BERPS_CAM_PAYLOAD % 4U == 0U, "chunk payload must be whole words");
#define BERPS_CAM_WORDS (BERPS_CAM_PAYLOAD / 4U) /* 359 words per DMA transfer */

/* Slots the sender has released but whose frames may still sit in the ETH TX
   descriptor ring: never handed to the DMA (the TX ring argument of main.c's
   payload ring, ETH_TX_DESC_CNT + 1). */
#define BERPS_CAM_RESERVE (ETH_TX_DESC_CNT + 1U)
/* Free slots needed to (re)arm a capture: both DMA targets plus a margin. */
#define BERPS_CAM_REARM_FREE 8U

#define BERPS_CAM_IRQ_PRIO 6U /* below TIM2 (5), level with USART2 and ETH: a chunk is
                                 137 us at PCLK 10.5 MHz, a critical section is far shorter */
#define BERPS_CAM_DRAIN_SPINS 4096U /* bound for the DCMI FIFO wait inside an ISR (no tick there) */
#define BERPS_CAM_ERR_MAX 64U       /* DMA errors before the stream gives up for good */
/* Restart: how long the blanking level is held after the capture is armed. The
   DCMI samples VSYNC on PCLK edges only, and compression mode 3 gates PCLK
   between the sensor's data packets (a packet every 1-2 ms when frames are
   small). Held for less than a packet gap the level is never seen, the falling
   edge starts nothing, and the watchdog below has to repeat the restart (t1090:
   5 stalls in 7 restarts at 58 KB per frame, 3 in 78 at 190 KB). One frame
   period of the slower mode (15 fps) covers every case. */
#define BERPS_CAM_VSYNC_HOLD_MS 80U
#define BERPS_CAM_STALL_PASSES 50U /* camera-task passes of 10 ms with no chunk before a restart: 0.5 s (was 2 s) */
/* Quality controller band, percent of the reservation: coarser above HIGH,
   finer below LOW (were 90 and 70). The lower band leaves room for a sudden
   brighter picture before the ring overflows (t1090: the light came on). */
#define BERPS_CAM_FILL_HIGH_PCT 75U
#define BERPS_CAM_FILL_LOW_PCT 55U
/* Fast quality step. The controller looks once a second; a picture that grows
   at once (the room light comes on: 43 -> 80 KB at 720p, 57 packets per cycle
   against 50 reserved, t1091 of 12-01) fills the ring within four frames. So the
   task also watches a short window: when the chunks of the last
   BERPS_CAM_FAST_PASSES passes (about 70 ms, two cycles, one frame at 15 fps)
   are more than the reservation carries in that time, the quality goes half as
   coarse again at once. The next fast step waits BERPS_CAM_FAST_HOLD_PASSES
   passes: the sensor takes the new value with its next frame. */
#define BERPS_CAM_FAST_PASSES 7U
#define BERPS_CAM_FAST_HOLD_PASSES 12U

/* Ring full: 1 = drop the data in place and go on when there is room (no halt,
   no restart over SCCB; see the DMA interrupt), 0 = halt the stream and let the
   camera task restart it, as until 12-01 (0.2 to 0.3 s without a frame). */
#ifndef BERPS_CAM_DISCARD_IN_PLACE
#define BERPS_CAM_DISCARD_IN_PLACE 1U
#endif

#define BERPS_CAM_FLAG_LAST 0x8000U  /* unused in the continuous stream, kept in the layout */
#define BERPS_CAM_FLAG_GAP 0x2000U   /* bytes were lost before this chunk (halt, error) */
#define BERPS_CAM_IDX_MASK 0x1FFFU   /* running chunk counter, wraps */

typedef uint8_t berps_cam_slot_t[BERPS_CAM_DGRAM];
#define BERPS_CAM_SLOT(i) (((berps_cam_slot_t *)BERPS_CAM_RING_BASE)[(i)])

typedef enum
{
    BERPS_CAM_OFF = 0,     /* stream never started or stopped by an error */
    BERPS_CAM_RUNNING = 1, /* capture armed, DMA running */
    BERPS_CAM_STARVED = 2, /* DMA halted mid-stream: no free slot; waits for releases */
    BERPS_CAM_PAUSED = 3,  /* capture off at a frame end, DMA armed: waits for releases */
    BERPS_CAM_DISCARD = 4, /* ring full: the DMA runs on over its two targets, their bytes are dropped;
                              ends by itself when the sender has made room (BERPS_CAM_DISCARD_IN_PLACE) */
} berps_cam_state_t;

/** Stream state shared between the two ISRs and the sender task. */
typedef struct
{
    volatile uint32_t head;  /* slot the DMA fills now (target CT); head+1 the other */
    volatile uint32_t cons;  /* next slot the sender takes */
    volatile uint32_t state; /* berps_cam_state_t */
    volatile uint16_t frame; /* VSYNC count (frame events seen) */
    volatile uint16_t chunk; /* running chunk counter, 13 bits used */
    /* counters for the readout */
    volatile uint32_t frames;    /* frames closed by the DCMI frame event */
    volatile uint32_t chunks;    /* chunks completed (full and partial) */
    volatile uint32_t truncated; /* frames cut short by a starved ring */
    volatile uint32_t rearms;    /* captures armed after starvation */
    volatile uint32_t dma_err;   /* DMA transfer or direct-mode errors */
    volatile uint32_t dcmi_ovr;  /* DCMI overrun flags seen */
    volatile uint32_t late_tc;   /* TC seen with the other target already complete */
    volatile uint32_t bytes;     /* JPEG bytes captured, wraps */
    volatile uint32_t last_len;  /* JPEG bytes of the last closed frame */
    volatile uint32_t ct_exp;    /* CT the DMA shows while filling head (0 = M0AR) */
    volatile uint32_t corrupt;   /* an overrun or FIFO error hit the frame in progress */
    volatile uint32_t stale;     /* words popped from the DCMI FIFO before an arm */
    volatile uint32_t gap;       /* the next closed chunk gets the gap flag */
    volatile uint32_t halts;     /* halts for starvation, errors, overruns */
    volatile uint32_t jpg_len;   /* sensor's JPEG length readback 0x4414-0x4416, 2 s in */
    volatile uint32_t jpg_regs;  /* 0x4417 (bit 0 = JFIFO overflow) << 8 | 0x4407 (QS) */
    volatile uint32_t regs_a;    /* 0x4713 << 24 | 0x3821 << 16 | 0x4740 << 8 | 0x471B */
    volatile uint32_t regs_b;    /* 0x471D << 24 | 0x460C << 16 | 0x4602 << 8 | 0x4603 */
    volatile uint32_t restarts;  /* software VSYNC edges given (one per (re)start) */
    volatile uint32_t stalls;    /* restarts by the task's watchdog: armed, no chunk for 2 s */
    volatile uint32_t pad_inv;   /* 1 = the VSYNC pad shows the inverse of 0x301A bit 6 */
    volatile uint32_t demand100; /* controller: packets per cycle the stream needs, x100 */
    volatile uint32_t budget;    /* controller: packets per slot the sender may send (from the sender) */
    volatile uint32_t qs_up;     /* controller: steps to a coarser quality */
    volatile uint32_t qs_down;   /* controller: steps to a finer quality */
    volatile uint32_t since_halt;/* controller: seconds since the last halt (saturates) */
    volatile uint32_t qs_fast;   /* controller: fast steps to a coarser quality (BERPS_CAM_FAST_PASSES) */
    volatile uint32_t discards;  /* times the ring was full and data was dropped in place, without a halt */
    volatile uint32_t discarded; /* chunks dropped in place */
} berps_cam_stream_t;

static berps_cam_stream_t g_cam_s;

/* Live JPEG quality (0x4407[5:0], quantization scale: larger = coarser =
   smaller frames). Not const: the camera task applies whatever this holds
   once a second, so writing it over SWD changes the stream's quality
   within a second, no reflash and no stream restart (the sensor's JPEG
   encoder reads the register per frame; the DCMI/DMA path never notices).
   32-bit so a plain -w32 SWD poke can set it.

   The datasheet (table 7-16) names only the bits ("QS: Quantization
   scale") and its own power-on default, 0x0C; it gives no range. Adafruit's
   own CircuitPython driver for this exact breakout (_COMPRESSION_CTRL07 =
   0x4407) is the closest thing to an official range: "Valid range is from
   2..54 inclusive", enforced in its setter. Measured 10-03 on this board:
   0 is degenerate (a small, flat file, not the sharpest), and 63 breaks the
   encoder outright (reproduced twice, a ~70-byte invalid JPEG) -- both
   excluded by Adafruit's bounds. BERPS_CAM_QS_MIN/MAX below clamp to that
   documented range rather than the raw 6-bit field, so a stray poke can
   change quality but never reproduce the broken 0/63 corners.

   Inside that range the ring adds its own, tighter floor: at 720p/30 with
   the GRADED load, 6 holds (0 halts/restarts over a clean 8 s window,
   repeated, ~74 KB/frame by the sensor's own readback, 0 Huffman errors in
   every sampled frame), while 5 and 4 thrash the ring (15-20
   halts+restarts per second, jpg_len jumping to 88-190 KB against a ring
   that holds about 100 KB usable) -- the frames that DO complete under
   that churn still decode clean, so BERPS_CAM_DUP_SEND/meter.py would not
   have caught it; only watching halts/restarts over a window did. 6 is the
   default below: the highest quality this stream has actually been proven
   stable at, not the highest the register allows. Only characterised at
   720p/30; 1080p/15 has more time per frame to drain the ring and was fine
   at 12 earlier, but 6 has not been separately proven there. */
#define BERPS_CAM_QS_DEFAULT 0x06U /* highest quality proven stable at 720p/30, see above; inside 2..54 */
#define BERPS_CAM_QS_MIN 2U
#define BERPS_CAM_QS_MAX 54U
volatile uint32_t g_cam_qs_want = BERPS_CAM_QS_DEFAULT;
static uint8_t g_cam_qs_applied = BERPS_CAM_QS_DEFAULT;

/* Quality controller. The frame size depends on the scene, the packets per
   slot do not: a quality that fits an empty ceiling overran the cap on a
   busier view (10-04: 720p at QS 6 went from 59 to 80 KB per frame, 55
   packets per cycle against a cap of 54, six halts per second). Once a
   second the camera task compares the chunks it produced, as packets per
   cycle including the duplicate sends, with the budget the sender passes in
   (berps_camera_set_budget: the load table's value for this node). Over
   90 % of it, or any halt in the last second: a step coarser. Under 70 %
   for five quiet seconds: one step finer, down to g_cam_qs_floor. Both
   ends stay inside BERPS_CAM_QS_MIN/MAX. g_cam_qs_auto = 0 hands the
   quality back to g_cam_qs_want as poked. */
volatile uint32_t g_cam_qs_auto = 1U;
volatile uint32_t g_cam_qs_floor = BERPS_CAM_QS_DEFAULT; /* finest quality the controller may choose */
static volatile uint32_t g_cam_budget_pkts = 0U; /* packets per slot, from the sender; 0 = unknown */
static volatile uint32_t g_cam_budget_dup = 1U;  /* sends per chunk, from the sender */

/* ---- autofocus (the OV5640's embedded AF engine, Adafruit's VM modules) ----
   The AF firmware is OmniVision's, redistributed by Adafruit as
   ov5640_autofocus.bin (GPL-2.0-only, copyright "Unknown"). It is deliberately
   NOT in this repository: the host writes it into g_cam_af_fw over SWD
   and sets g_cam_af_fw_len; the camera task then
   downloads it over SCCB and runs one focus. Whether to embed the blob in the
   firmware, and under which licence, is a decision for the project owner. */
#define BERPS_CAM_AF_FW_MAX 4096U
#define OV5640_AF_REG_MCU 0x3000U
#define OV5640_AF_CMD_MAIN 0x3022U
#define OV5640_AF_CMD_ACK 0x3023U
#define OV5640_AF_PARA0 0x3024U
#define OV5640_AF_FW_STATUS 0x3029U
#define OV5640_AF_CMD_TRIGGER 0x03U
#define OV5640_AF_CMD_PAUSE 0x06U
#define OV5640_AF_CMD_RELEASE 0x08U
#define OV5640_AF_STAT_IDLE 0x70U
#define OV5640_AF_STAT_FOCUSED 0x10U

static uint8_t g_cam_af_fw[BERPS_CAM_AF_FW_MAX];
volatile uint32_t g_cam_af_fw_len = 0U;   /* host: length of g_cam_af_fw in bytes */
volatile uint32_t g_cam_af_request = 0U;  /* host: 1 = load (once) and focus, 2 = release */
volatile uint32_t g_cam_af_state = 0U;    /* 0 idle, 1 loading, 2 focusing, 3 focused, 4 failed, 5 released */
volatile uint32_t g_cam_af_loaded = 0U;   /* 1 once the firmware is running */
volatile uint32_t g_cam_af_status = 0U;   /* last read of 0x3029 */
volatile uint32_t g_cam_af_zones[5];      /* 0x3024-0x3028 after a focus: nonzero = in focus */

#if BERPS_CAMERA_BENCH
/* Census order matches berps_cam_diag_t.toggles. */
static const berps_cam_pin_t g_cam_pins[BERPS_CAM_PINS] = {
    {GPIOC, 6U}, {GPIOC, 7U}, {GPIOC, 8U}, {GPIOC, 9U},  /* D0-D3 */
    {GPIOC, 11U}, {GPIOB, 6U}, {GPIOB, 8U}, {GPIOB, 9U}, /* D4-D7 */
    {GPIOA, 6U}, {GPIOA, 4U}, {GPIOG, 9U},              /* PCLK HS VS */
};
#endif /* BERPS_CAMERA_BENCH */

/**
 * @brief One-time I2C2 peripheral and pin bring-up (PB10/PB11, AF4).
 *
 * Open-drain with internal pull-ups as a fallback; the Adafruit breakout
 * carries its own bus pull-ups, the internals just keep an unwired bench
 * board from floating. Kernel clock = HSI16 (always on at boot).
 *
 * @return true if the peripheral initialized.
 */
static bool berps_camera_i2c_up(void)
{
    if (g_cam_i2c_up)
    {
        return true;
    }

    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_I2C2_CLK_ENABLE();

    /* I2C2 kernel clock <- HSI16 (RM0410: DCKCFGR2.I2C2SEL = 0b10) */
    {
        RCC_PeriphCLKInitTypeDef pclk = {0};
        pclk.PeriphClockSelection = RCC_PERIPHCLK_I2C2;
        pclk.I2c2ClockSelection = RCC_I2C2CLKSOURCE_HSI;
        if (HAL_RCCEx_PeriphCLKConfig(&pclk) != HAL_OK)
        {
            return false;
        }
    }

    {
        GPIO_InitTypeDef g = {0};
        g.Pin = GPIO_PIN_10 | GPIO_PIN_11;
        g.Mode = GPIO_MODE_AF_OD;
        g.Pull = GPIO_PULLUP;
        g.Speed = GPIO_SPEED_FREQ_LOW; /* 100 kHz bus, no need for edges */
        g.Alternate = GPIO_AF4_I2C2;
        HAL_GPIO_Init(GPIOB, &g);
    }

    g_cam_i2c.Instance = I2C2;
    g_cam_i2c.Init.Timing = BERPS_CAM_I2C_TIMING;
    g_cam_i2c.Init.OwnAddress1 = 0;
    g_cam_i2c.Init.AddressingMode = I2C_ADDRESSINGMODE_7BIT;
    g_cam_i2c.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
    g_cam_i2c.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
    g_cam_i2c.Init.NoStretchMode = I2C_NOSTRETCH_DISABLE;
    if (HAL_I2C_Init(&g_cam_i2c) != HAL_OK)
    {
        return false;
    }
    g_cam_i2c_up = true;
    return true;
}

/**
 * @brief Read one OV5640 register over SCCB.
 *
 * @param reg      16-bit register address.
 * @param[out] val Register value on success.
 * @return true on ACKed read, false on any bus error/timeout (50 ms).
 */
static bool berps_camera_read_reg(uint16_t reg, uint8_t *val)
{
    return HAL_I2C_Mem_Read(&g_cam_i2c, OV5640_SCCB_ADDR, reg,
                            I2C_MEMADD_SIZE_16BIT, val, 1U, 50U) == HAL_OK;
}

/**
 * @brief Write one OV5640 register over SCCB.
 *
 * @param reg 16-bit register address.
 * @param val Value to write.
 * @return true on an ACKed write, false on any bus error/timeout (50 ms).
 */
static bool berps_camera_write_reg(uint16_t reg, uint8_t val)
{
    return HAL_I2C_Mem_Write(&g_cam_i2c, OV5640_SCCB_ADDR, reg,
                             I2C_MEMADD_SIZE_16BIT, &val, 1U, 50U) == HAL_OK;
}

/**
 * @brief Write a {register, value} table, counting the failed writes.
 *
 * Pauses 10 ms after a software reset (0x3008 bit 7) so the sensor is
 * listening again before the next write.
 *
 * @param tbl Table of {register, value} pairs.
 * @param n   Number of pairs.
 */
static void berps_camera_write_table(const uint16_t (*tbl)[2], uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
    {
        if (!berps_camera_write_reg(tbl[i][0], (uint8_t)tbl[i][1]))
        {
            g_cam_i2c_errors++;
        }
        if (tbl[i][0] == OV5640_REG_SYS_CTRL0 && (tbl[i][1] & 0x80U) != 0U)
        {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

/**
 * @brief Route the 11 DCMI pins (AF13) and clock the DCMI and DMA2.
 *
 * D0-D7 = PC6 PC7 PC8 PC9 PC11 PB6 PB8 PB9, PIXCLK = PA6, HSYNC = PA4,
 * VSYNC = PG9. None of them is used anywhere else in the firmware.
 */
static void berps_camera_dcmi_pins(void)
{
    GPIO_InitTypeDef g = {0};

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOG_CLK_ENABLE();
    __HAL_RCC_DCMI_CLK_ENABLE();
    __HAL_RCC_DMA2_CLK_ENABLE();

    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_NOPULL;
    g.Speed = GPIO_SPEED_FREQ_HIGH;
    g.Alternate = GPIO_AF13_DCMI;

    g.Pin = GPIO_PIN_4 | GPIO_PIN_6;
    HAL_GPIO_Init(GPIOA, &g);
    g.Pin = GPIO_PIN_6 | GPIO_PIN_8 | GPIO_PIN_9;
    HAL_GPIO_Init(GPIOB, &g);
    g.Pin = GPIO_PIN_6 | GPIO_PIN_7 | GPIO_PIN_8 | GPIO_PIN_9 | GPIO_PIN_11;
    HAL_GPIO_Init(GPIOC, &g);
    g.Pin = GPIO_PIN_9;
    HAL_GPIO_Init(GPIOG, &g);
}

#if BERPS_CAMERA_BENCH
/**
 * @brief Count level changes on every DCMI pin for a while.
 *
 * Reads the GPIO input registers, which follow the pins in alternate-function
 * mode too. A pin that never changes is not wired, or the sensor does not
 * drive it. VSYNC and HSYNC are slow enough to count; PCLK and the data lines
 * alias at the sampling rate, so for them only zero against non-zero counts.
 *
 * @param ms Census length in milliseconds.
 */
static void berps_camera_census(uint32_t ms)
{
    uint32_t prev[BERPS_CAM_PINS];
    uint32_t t0 = HAL_GetTick();

    for (uint32_t i = 0; i < BERPS_CAM_PINS; i++)
    {
        prev[i] = (g_cam_pins[i].port->IDR >> g_cam_pins[i].bit) & 1U;
    }
    while ((HAL_GetTick() - t0) < ms)
    {
        for (uint32_t i = 0; i < BERPS_CAM_PINS; i++)
        {
            uint32_t v = (g_cam_pins[i].port->IDR >> g_cam_pins[i].bit) & 1U;
            if (v != prev[i])
            {
                g_cam_diag.toggles[i]++;
                prev[i] = v;
            }
        }
        g_cam_diag.census_samples++;
    }
}

/**
 * @brief Capture one snapshot frame into g_cam_frame by DCMI and DMA2.
 *
 * Register-level and polled: no DCMI HAL module and no interrupt handler, so
 * nothing outside this file changes. The DCMI settings are those of ST's
 * OV5640 board code (STM32F769I-EVAL): 8-bit, hardware sync, PCLK rising,
 * HSYNC and VSYNC polarity high. DMA2 Stream1 Channel 1 is the DCMI request.
 *
 * @param[out] shot      Result record.
 * @param      timeout_ms Give up after this long.
 */
static void berps_camera_snapshot(berps_cam_shot_t *shot, uint32_t timeout_ms)
{
    DMA_Stream_TypeDef *s = DMA2_Stream1;
    uint32_t t0;

    DCMI->CR = 0U;
    DCMI->IER = 0U;
    DCMI->ICR = DCMI_ICR_FRAME_ISC | DCMI_ICR_OVR_ISC | DCMI_ICR_ERR_ISC |
                DCMI_ICR_VSYNC_ISC | DCMI_ICR_LINE_ISC;

    s->CR &= ~DMA_SxCR_EN;
    while ((s->CR & DMA_SxCR_EN) != 0U)
    {
    }
    DMA2->LIFCR = DMA_LIFCR_CTCIF1 | DMA_LIFCR_CHTIF1 | DMA_LIFCR_CTEIF1 |
                  DMA_LIFCR_CDMEIF1 | DMA_LIFCR_CFEIF1;
    s->PAR = (uint32_t)&DCMI->DR;
    s->M0AR = (uint32_t)g_cam_frame;
    s->NDTR = BERPS_CAM_FRAME_WORDS;
    s->FCR = 0U; /* direct mode, as in ST's camera code */
    s->CR = (1U << DMA_SxCR_CHSEL_Pos) | DMA_SxCR_PL_1 | DMA_SxCR_MSIZE_1 |
            DMA_SxCR_PSIZE_1 | DMA_SxCR_MINC;
    s->CR |= DMA_SxCR_EN;

    /* Frame start made in software too (PG9 pulled high, then low): with the
       VS wire open the capture still begins, at a random line; the DMA then
       fills the buffer and the PC rolls the picture into place. With the wire
       on, the sensor's VSYNC dominates the weak pull. */
    GPIOG->PUPDR = (GPIOG->PUPDR & ~(3UL << 18)) | (1UL << 18);
    DCMI->CR = DCMI_CR_CM | DCMI_CR_PCKPOL | DCMI_CR_HSPOL | DCMI_CR_VSPOL;
    DCMI->CR |= DCMI_CR_ENABLE;
    DCMI->CR |= DCMI_CR_CAPTURE;
    GPIOG->PUPDR = (GPIOG->PUPDR & ~(3UL << 18)) | (2UL << 18);

    t0 = HAL_GetTick();
    while ((DCMI->RISR & DCMI_RIS_FRAME_RIS) == 0U && s->NDTR != 0U &&
           (HAL_GetTick() - t0) < timeout_ms)
    {
    }
    shot->ms = HAL_GetTick() - t0;
    shot->ris = DCMI->RISR;
    shot->ok = ((shot->ris & DCMI_RIS_FRAME_RIS) != 0U || s->NDTR == 0U) ? 1U : 0U;
    shot->ndtr = s->NDTR;
    shot->lisr = DMA2->LISR;

    DCMI->CR &= ~DCMI_CR_CAPTURE;
    s->CR &= ~DMA_SxCR_EN;
    DCMI->CR &= ~DCMI_CR_ENABLE;
}

/**
 * @brief Bench bring-up: set the sensor up, census the pins, grab two frames.
 *
 * Frame 1 is the sensor's colour-bar test pattern: known content, so a dead
 * or swapped data line shows; its middle line is kept in g_cam_diag. Frame 2
 * is the live image and stays in g_cam_frame for an SWD readout. Takes about
 * two seconds; runs once, from the default task at boot.
 */
static void berps_camera_bench_capture(void)
{
    memset(&g_cam_diag, 0, sizeof(g_cam_diag));
    g_cam_diag.magic = BERPS_CAM_DIAG_MAGIC;
    g_cam_diag.stage = 1U;

    berps_camera_write_table(g_ov5640_qqvga_rgb565,
                             BERPS_CAM_ARRAY_LEN(g_ov5640_qqvga_rgb565));
    if (!berps_camera_write_reg(OV5640_REG_PRE_ISP_TEST, OV5640_COLOR_BAR_ON))
    {
        g_cam_diag.i2c_errors++;
    }
    g_cam_diag.stage = 2U;

    berps_camera_dcmi_pins();
    vTaskDelay(pdMS_TO_TICKS(300)); /* a few frames to start streaming */
    berps_camera_census(200U);
    g_cam_diag.stage = 3U;

    berps_camera_snapshot(&g_cam_diag.shot[0], 1000U);
    memcpy(g_cam_diag.bar_line,
           (const uint8_t *)g_cam_frame + (BERPS_CAM_H / 2U) * BERPS_CAM_W * 2U,
           sizeof(g_cam_diag.bar_line));
    g_cam_diag.stage = 4U;

    if (!berps_camera_write_reg(OV5640_REG_PRE_ISP_TEST, 0x00U))
    {
        g_cam_diag.i2c_errors++;
    }
    vTaskDelay(pdMS_TO_TICKS(1500)); /* auto exposure and white balance */
    berps_camera_snapshot(&g_cam_diag.shot[1], 1000U);
    g_cam_diag.i2c_errors = g_cam_i2c_errors;
    g_cam_diag.stage = 5U;
}

#endif /* BERPS_CAMERA_BENCH */

/* ---- stream helpers --------------------------------------------------- */

/**
 * @brief Drive the sensor's VSYNC pad from a register bit (SCCB, task context).
 * @param high true = pad high (the DCMI's active level: blanking).
 * @return true when both writes were acknowledged.
 */
static bool berps_cam_vsync_pad(bool high)
{
    uint8_t v = 0;
    if (!berps_camera_read_reg(OV5640_REG_PAD_VALUE01, &v))
    {
        return false;
    }
    v = high ? (uint8_t)(v | OV5640_PAD_VSYNC) : (uint8_t)(v & (uint8_t)~OV5640_PAD_VSYNC);
    return berps_camera_write_reg(OV5640_REG_PAD_VALUE01, v);
}

/**
 * @brief Slots the DMA may still take: the ring minus ready, active and reserved.
 * @return Free slot count (0 when the sender lags).
 */
static uint32_t berps_cam_free(void)
{
    uint32_t used = (g_cam_s.head - g_cam_s.cons + BERPS_CAM_SLOTS) % BERPS_CAM_SLOTS;
    uint32_t taken = used + 2U + BERPS_CAM_RESERVE; /* ready + two targets + in flight */
    return (taken >= BERPS_CAM_SLOTS) ? 0U : (BERPS_CAM_SLOTS - taken);
}

/**
 * @brief Write the camera header of a slot.
 * @param i     Slot index.
 * @param idx   Chunk index with flag bits.
 * @param len   JPEG bytes in the slot.
 */
static void berps_cam_stamp(uint32_t i, uint16_t idx, uint16_t len)
{
    uint8_t *b = BERPS_CAM_SLOT(i);
    uint16_t fr = g_cam_s.frame;
    b[28] = 0U;    /* schedule blob count 0: no schedule carried */
    b[29] = 0x43U; /* 'C' */
    memcpy(b + 30, &fr, 2);
    memcpy(b + 32, &idx, 2);
    memcpy(b + 34, &len, 2);
}

/**
 * @brief MPU region 2: the ring as Normal non-cacheable, like region 1.
 *
 * Regions 0 and 1 belong to the generated MPU_Config(); region 7 is the
 * camera's (the highest number wins where regions overlap) and is written
 * while the MPU runs, which the Cortex-M7 permits for a region that was
 * disabled (the HAL clears RASR.ENABLE first and writes it last).
 */
static void berps_cam_mpu(void)
{
    MPU_Region_InitTypeDef r = {0};
    r.Enable = MPU_REGION_ENABLE;
    r.Number = MPU_REGION_NUMBER7; /* the top one: CubeMX hands out 0, 1, 2, ... */
    r.BaseAddress = BERPS_CAM_RING_BASE;
    r.Size = MPU_REGION_SIZE_128KB;
    r.SubRegionDisable = 0x0U;
    r.TypeExtField = MPU_TEX_LEVEL1;
    r.AccessPermission = MPU_REGION_FULL_ACCESS;
    r.DisableExec = MPU_INSTRUCTION_ACCESS_DISABLE;
    r.IsShareable = MPU_ACCESS_SHAREABLE;
    r.IsCacheable = MPU_ACCESS_NOT_CACHEABLE;
    r.IsBufferable = MPU_ACCESS_NOT_BUFFERABLE;
    HAL_MPU_ConfigRegion(&r);
    __DSB();
    __ISB();
    /* Lines of the ring that the D-cache may hold from before the region
       existed would shadow DMA writes: drop them. */
    SCB_InvalidateDCache_by_Addr((uint32_t *)BERPS_CAM_RING_BASE, (int32_t)BERPS_CAM_RING_SIZE);
}

/**
 * @brief Program the DMA for a fresh capture into head and head+1 and arm the DCMI.
 *
 * Call with the stream stopped (DMA disabled, DCMI off) and the sensor's
 * VSYNC pad held high: the capture begins at the pad's falling edge, which
 * berps_cam_restart() gives after this returns, and never ends.
 */
static void berps_cam_arm(void)
{
    DMA_Stream_TypeDef *d = DMA2_Stream1;

    d->CR &= ~DMA_SxCR_EN;
    while ((d->CR & DMA_SxCR_EN) != 0U)
    {
    }
    DMA2->LIFCR = DMA_LIFCR_CTCIF1 | DMA_LIFCR_CHTIF1 | DMA_LIFCR_CTEIF1 |
                  DMA_LIFCR_CDMEIF1 | DMA_LIFCR_CFEIF1;
    d->PAR = (uint32_t)&DCMI->DR;
    d->M0AR = (uint32_t)BERPS_CAM_SLOT(g_cam_s.head) + BERPS_CAM_HDR;
    d->M1AR = (uint32_t)BERPS_CAM_SLOT((g_cam_s.head + 1U) % BERPS_CAM_SLOTS) + BERPS_CAM_HDR;
    d->NDTR = BERPS_CAM_WORDS;
    d->FCR = 0U; /* direct mode: one word per request */
    d->CR = (1U << DMA_SxCR_CHSEL_Pos) | DMA_SxCR_PL_1 | DMA_SxCR_MSIZE_1 |
            DMA_SxCR_PSIZE_1 | DMA_SxCR_MINC | DMA_SxCR_DBM | DMA_SxCR_CIRC |
            DMA_SxCR_TCIE | DMA_SxCR_TEIE | DMA_SxCR_DMEIE; /* CT = 0: M0AR first */
    g_cam_s.ct_exp = 0U;
    g_cam_s.corrupt = 0U;
    g_cam_s.gap = 1U; /* a (re)start begins at the next VSYNC: bytes before it are gone */

    /* HSYNC polarity as in the RGB bench: with it cleared the capture saw no
       data at all (test of 10-02 09:27), so the sensor's HREF high is the
       data side in JPEG mode too. */
    DCMI->CR = DCMI_CR_JPEG | ((BERPS_CAM_PCKPOL != 0) ? DCMI_CR_PCKPOL : 0U) | DCMI_CR_HSPOL | DCMI_CR_VSPOL; /* continuous: one endless frame */
    DCMI->CR |= DCMI_CR_ENABLE;
    /* Words left in the DCMI FIFO by a halt mid-frame would lead the next
       frame: pop them (a DR read pops one). Whether ENABLE = 0 empties the
       FIFO is not documented; this makes it irrelevant. */
    for (uint32_t n = 0U; n < 8U && (DCMI->SR & DCMI_SR_FNE) != 0U; n++)
    {
        (void)DCMI->DR;
        g_cam_s.stale++;
    }
    DCMI->ICR = DCMI_ICR_FRAME_ISC | DCMI_ICR_OVR_ISC | DCMI_ICR_ERR_ISC |
                DCMI_ICR_VSYNC_ISC | DCMI_ICR_LINE_ISC;
    DCMI->IER = DCMI_IER_OVR_IE; /* no frame events: the frame never ends */
    d->CR |= DMA_SxCR_EN;  /* DMA first, then the capture (RM0410, CAPTURE note) */
    DCMI->CR |= DCMI_CR_CAPTURE;
    g_cam_s.state = BERPS_CAM_RUNNING;
}

/**
 * @brief Stop the DMA, then the capture (mid-frame allowed).
 *
 * Order per RM0410: the stream first (EN = 0 completes the transfer in
 * flight), then the peripheral. The DCMI stays enabled; CAPTURE is dropped.
 *
 * @param[out] full true when the chunk at head completed without its TC
 *                  interrupt having run (CT moved on): it holds a full chunk.
 * @return Bytes the DMA wrote into the target it was on when it stopped.
 */
static uint32_t berps_cam_halt(bool *full)
{
    DMA_Stream_TypeDef *d = DMA2_Stream1;
    uint32_t ndtr;

    d->CR &= ~DMA_SxCR_EN;
    while ((d->CR & DMA_SxCR_EN) != 0U)
    {
    }
    ndtr = d->NDTR;
    *full = (((d->CR & DMA_SxCR_CT) != 0U) ? 1U : 0U) != g_cam_s.ct_exp;
    DMA2->LIFCR = DMA_LIFCR_CTCIF1 | DMA_LIFCR_CHTIF1 | DMA_LIFCR_CTEIF1 |
                  DMA_LIFCR_CDMEIF1 | DMA_LIFCR_CFEIF1;
    DCMI->CR &= ~DCMI_CR_CAPTURE;
    DCMI->CR &= ~DCMI_CR_ENABLE; /* continuous mode: only this stops it now */
    return (ndtr > BERPS_CAM_WORDS) ? 0U : (BERPS_CAM_WORDS - ndtr) * 4U;
}

/**
 * @brief Close the chunk at head with len bytes and the given flags, advance head.
 * @param len   JPEG bytes in the chunk.
 * @param flags BERPS_CAM_FLAG_* bits.
 */
static void berps_cam_close(uint32_t len, uint16_t flags)
{
    if (g_cam_s.gap != 0U)
    {
        flags |= BERPS_CAM_FLAG_GAP;
        g_cam_s.gap = 0U;
    }
    if (g_cam_s.corrupt != 0U)
    {
        flags |= BERPS_CAM_FLAG_GAP; /* an overrun or bus error lost words in here */
        g_cam_s.corrupt = 0U;
    }
    berps_cam_stamp(g_cam_s.head, (uint16_t)((g_cam_s.chunk & BERPS_CAM_IDX_MASK) | flags),
                    (uint16_t)len);
    g_cam_s.head = (g_cam_s.head + 1U) % BERPS_CAM_SLOTS;
    g_cam_s.chunk++;
    g_cam_s.chunks++;
    g_cam_s.bytes += len;
    g_cam_s.last_len += len;
}

/**
 * @brief Frame event bookkeeping: the VSYNC count carried in the headers.
 */
static void berps_cam_frame_seen(void)
{
    g_cam_s.frames++;
    g_cam_s.frame++;
}

/**
 * @brief Halt the stream here: close what the DMA wrote, then re-arm or wait.
 *
 * Used by starvation, the DMA error paths and the overrun. After the halt,
 * a chunk the DMA completed without its TC having been served is closed as
 * full, then the bytes of the target the DMA stopped on close a partial
 * chunk; the camera task restarts the stream (gap flagged) once the ring
 * has room again.
 */
static void berps_cam_halt_stream(void)
{
    bool full = false;
    const bool dropping = (g_cam_s.state == BERPS_CAM_DISCARD); /* what the targets hold was given up already */
    uint32_t part = berps_cam_halt(&full);

    g_cam_s.halts++;
    if (full && !dropping)
    {
        berps_cam_close(BERPS_CAM_PAYLOAD, 0U);
    }
    if (part > 0U && !dropping)
    {
        berps_cam_close(part, 0U);
    }
    g_cam_s.last_len = 0U;
    g_cam_s.state = BERPS_CAM_STARVED; /* the camera task restarts it (SCCB needed) */
}

/**
 * @brief DMA2 Stream1: one chunk complete.
 *
 * The target that completed is the one CT moved away from; ct_exp tracks
 * where CT must be while head is being filled, so a completion the ISR is
 * late for (CT already back) is detected: the stream is halted and resumed
 * with a gap rather than delivered with a chunk the DMA overwrote. After closing head, the
 * register CT no longer points at gets the slot after the one now filling.
 */
void DMA2_Stream1_IRQHandler(void)
{
    DMA_Stream_TypeDef *d = DMA2_Stream1;
    uint32_t lisr = DMA2->LISR;

    if ((lisr & (DMA_LISR_TEIF1 | DMA_LISR_DMEIF1 | DMA_LISR_FEIF1)) != 0U)
    {
        DMA2->LIFCR = DMA_LIFCR_CTEIF1 | DMA_LIFCR_CDMEIF1 | DMA_LIFCR_CFEIF1;
        g_cam_s.dma_err++;
        g_cam_s.corrupt = 1U;
        if ((lisr & DMA_LISR_TEIF1) != 0U || g_cam_s.dma_err > BERPS_CAM_ERR_MAX)
        {
            /* A transfer error disabled the stream (a wrong MxAR write); the
               frame is lost. Give up only after many: the sender then idles. */
            if (g_cam_s.state == BERPS_CAM_RUNNING || g_cam_s.state == BERPS_CAM_DISCARD)
            {
                berps_cam_halt_stream();
            }
            if (g_cam_s.dma_err > BERPS_CAM_ERR_MAX)
            {
                bool full;
                (void)berps_cam_halt(&full);
                g_cam_s.state = BERPS_CAM_OFF;
            }
            return;
        }
        /* a direct-mode or FIFO error costs one word: mark the frame, go on */
    }
    if ((lisr & DMA_LISR_TCIF1) == 0U)
    {
        return;
    }
    DMA2->LIFCR = DMA_LIFCR_CTCIF1 | DMA_LIFCR_CHTIF1;
#if BERPS_CAM_DISCARD_IN_PLACE
    if (g_cam_s.state == BERPS_CAM_DISCARD)
    {
        /* The ring was full: the DMA runs on over the two targets it has, head
           and head+1; nothing is closed, their bytes are dropped. It ends when
           the sender has made room AND the DMA has just gone back to head (CT
           as while head is filled): from there head is written from its start,
           head+1 is the other target, exactly as after an arm, and the next TC
           closes head with the gap flag. Read from the real CT each time, so a
           late interrupt in here cannot put the bookkeeping out of step. */
        g_cam_s.discarded++;
        if ((((d->CR & DMA_SxCR_CT) != 0U) ? 1U : 0U) == g_cam_s.ct_exp && berps_cam_free() >= BERPS_CAM_REARM_FREE)
        {
            g_cam_s.gap = 1U;
            g_cam_s.state = BERPS_CAM_RUNNING;
        }
        return;
    }
#endif
    if (g_cam_s.state != BERPS_CAM_RUNNING && g_cam_s.state != BERPS_CAM_PAUSED)
    {
        return; /* a halt cleared the flags; a TC pended before it finds nothing to do */
    }
    g_cam_s.ct_exp ^= 1U; /* the DMA moved on to head+1 */
    if ((((d->CR & DMA_SxCR_CT) != 0U) ? 1U : 0U) != g_cam_s.ct_exp)
    {
        /* Late by a whole chunk: head+1 completed too and the DMA is back on
           head's register, overwriting it. The frame cannot be trusted. */
        g_cam_s.late_tc++;
        g_cam_s.ct_exp ^= 1U; /* halt() reads it: CT is where it is */
        g_cam_s.corrupt = 1U; /* head was overwritten: the stream has a hole here */
        berps_cam_halt_stream();
        return;
    }
#if BERPS_CAM_DISCARD_IN_PLACE
    if (berps_cam_free() <= 1U)
    {
        /* Starved: the sender is behind. Closing head would need head+2 as the
           next target, and with the closed chunk counted no slot is free for
           it (the same point at which the stream was halted until 12-01). The
           stream is not halted: a halt costs a restart over SCCB, 0.2 to 0.3 s
           without a frame. The DMA keeps the two targets it has; the chunk
           just completed at head is given up, and so is everything until the
           sender has made room. The frame in progress is lost either way. */
        g_cam_s.ct_exp ^= 1U; /* back again: ct_exp stays "CT while the DMA fills head" */
        g_cam_s.discards++;
        g_cam_s.discarded++;
        g_cam_s.truncated++;
        g_cam_s.gap = 1U;
        g_cam_s.last_len = 0U;
        g_cam_s.state = BERPS_CAM_DISCARD;
        return;
    }
    berps_cam_close(BERPS_CAM_PAYLOAD, 0U);
#else
    berps_cam_close(BERPS_CAM_PAYLOAD, 0U);
    if (berps_cam_free() == 0U)
    {
        berps_cam_halt_stream(); /* starved: the sender is behind */
        return;
    }
#endif
    {
        uint32_t next = (uint32_t)BERPS_CAM_SLOT((g_cam_s.head + 1U) % BERPS_CAM_SLOTS) + BERPS_CAM_HDR;
        if (g_cam_s.ct_exp != 0U)
        {
            d->M0AR = next; /* CT = 1: M1AR is being filled, M0AR is free */
        }
        else
        {
            d->M1AR = next;
        }
    }
}

/**
 * @brief DCMI: overrun (the only event with the frame never ending).
 *
 * An overrun lost words and, per RM0410, stopped the capture: halt, mark
 * the chunk, and leave the restart to the camera task.
 */
void DCMI_IRQHandler(void)
{
    uint32_t misr = DCMI->MISR;

    if ((misr & DCMI_MIS_OVR_MIS) != 0U)
    {
        DCMI->ICR = DCMI_ICR_OVR_ISC;
        g_cam_s.dcmi_ovr++;
        g_cam_s.corrupt = 1U;
        if (g_cam_s.state == BERPS_CAM_RUNNING || g_cam_s.state == BERPS_CAM_DISCARD)
        {
            berps_cam_halt_stream();
        }
    }
    if ((misr & DCMI_MIS_FRAME_MIS) != 0U)
    {
        DCMI->ICR = DCMI_ICR_FRAME_ISC;
        berps_cam_frame_seen(); /* only if a real VSYNC edge ever got through */
    }
    DCMI->ICR = DCMI_ICR_ERR_ISC | DCMI_ICR_VSYNC_ISC | DCMI_ICR_LINE_ISC;
}

/**
 * @brief (Re)start the stream: DMA armed, then one software VSYNC edge.
 *
 * Task context (SCCB). The pad is driven high (the DCMI's blanking level),
 * the DMA and DCMI are armed, then the pad goes low: the DCMI takes that as
 * the frame start and captures from there on.
 */
static void berps_cam_restart(void)
{
    /* The frame start is a falling VSYNC edge at PG9, made in software from
       both ends at once: the sensor's register-driven pad and PG9's own weak
       pull agree, so the edge comes whether the VS wire is connected or not
       (it came loose on 10-02 and the stream stalled). Which pad register
       value makes the pin high is not documented (0x4740 bit 0 may invert
       it): with the wire on, PG9's read-back decides. */
    bool hi = true;
    GPIOG->PUPDR = (GPIOG->PUPDR & ~(3UL << 18)) | (1UL << 18); /* PG9 pull-up: blanking */
    (void)berps_cam_vsync_pad(hi);
    if ((GPIOG->IDR & GPIO_PIN_9) == 0U)
    {
        hi = false;
        (void)berps_cam_vsync_pad(hi);
    }
    g_cam_s.pad_inv = hi ? 0U : 1U;
    NVIC_DisableIRQ(DMA2_Stream1_IRQn);
    NVIC_DisableIRQ(DCMI_IRQn);
    berps_cam_arm();
    NVIC_EnableIRQ(DCMI_IRQn);
    NVIC_EnableIRQ(DMA2_Stream1_IRQn);
    vTaskDelay(pdMS_TO_TICKS(BERPS_CAM_VSYNC_HOLD_MS)); /* the DCMI must clock the blanking level in: see the define */
    (void)berps_cam_vsync_pad(!hi);                              /* sensor pad low ... */
    GPIOG->PUPDR = (GPIOG->PUPDR & ~(3UL << 18)) | (2UL << 18); /* ... and PG9 pulled low: the frame starts */
    g_cam_s.restarts++;
}

/**
 * @brief Write a block of bytes to consecutive OV5640 registers over SCCB.
 *
 * Used for the AF firmware download, where single-byte writes would take
 * about 2.5 s for the 4 KB image.
 *
 * @param reg  First 16-bit register address.
 * @param data Bytes to write.
 * @param n    Number of bytes (at most 254 per call, the sensor's limit).
 * @return true on an ACKed write.
 */
static bool berps_camera_write_block(uint16_t reg, const uint8_t *data, uint16_t n)
{
    return HAL_I2C_Mem_Write(&g_cam_i2c, OV5640_SCCB_ADDR, reg, I2C_MEMADD_SIZE_16BIT,
                             (uint8_t *)data, n, 100U) == HAL_OK;
}

/**
 * @brief Download the AF firmware and wait until the AF engine reports idle.
 *
 * Same sequence as Adafruit's autofocus_init_from_bitstream(): reset the AF
 * coprocessor (0x3000 = 0x20), write the image to 0x8000 in 254-byte blocks,
 * clear the command registers, set the status to 0x7F, start the MCU (0x3000 =
 * 0x00), then poll 0x3029 for 0x70 (idle, lens at the far end).
 *
 * @return true when the engine is idle with the firmware running.
 */
static bool berps_cam_af_load(void)
{
    uint32_t len = g_cam_af_fw_len;
    uint32_t off;

    if (len == 0U || len > BERPS_CAM_AF_FW_MAX)
    {
        return false;
    }
    if (!berps_camera_write_reg(OV5640_AF_REG_MCU, 0x20U))
    {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    for (off = 0U; off < len; off += 254U)
    {
        uint32_t left = len - off;
        uint16_t n = (uint16_t)((left < 254U) ? left : 254U);
        if (!berps_camera_write_block((uint16_t)(0x8000U + off), &g_cam_af_fw[off], n))
        {
            return false;
        }
    }
    for (uint16_t r = 0x3022U; r <= 0x3028U; r++)
    {
        (void)berps_camera_write_reg(r, 0x00U);
    }
    (void)berps_camera_write_reg(OV5640_AF_FW_STATUS, 0x7FU);
    (void)berps_camera_write_reg(OV5640_AF_REG_MCU, 0x00U);
    for (uint32_t i = 0U; i < 100U; i++)
    {
        uint8_t st = 0U;
        if (berps_camera_read_reg(OV5640_AF_FW_STATUS, &st))
        {
            g_cam_af_status = st;
            if (st == OV5640_AF_STAT_IDLE)
            {
                return true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

/**
 * @brief Send one AF command and wait for the engine to acknowledge it.
 *
 * @param cmd Command byte for 0x3022 (see OV5640_AF_CMD_*).
 * @return true when the ACK register (0x3023) returns to 0, within about 10 s.
 */
static bool berps_cam_af_cmd(uint8_t cmd)
{
    uint8_t ack = 1U;
    (void)berps_camera_write_reg(OV5640_AF_CMD_ACK, 0x01U);
    (void)berps_camera_write_reg(OV5640_AF_CMD_MAIN, cmd);
    for (uint32_t i = 0U; i < 1000U; i++)
    {
        if (berps_camera_read_reg(OV5640_AF_CMD_ACK, &ack) && ack == 0U)
        {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

/**
 * @brief Run one autofocus: release, trigger, then read the five zones.
 *
 * Leaves the lens where the engine put it: the command sequence ends with the
 * trigger, as in Adafruit's autofocus(). A zone reading of zero means that zone
 * did not focus; at least one nonzero zone counts as success.
 *
 * @return true when at least one zone reports focus.
 */
static bool berps_cam_af_focus(void)
{
    bool any = false;
    if (!berps_cam_af_cmd(OV5640_AF_CMD_RELEASE) || !berps_cam_af_cmd(OV5640_AF_CMD_TRIGGER))
    {
        return false;
    }
    for (uint32_t i = 0U; i < 5U; i++)
    {
        uint8_t z = 0U;
        (void)berps_camera_read_reg((uint16_t)(OV5640_AF_PARA0 + i), &z);
        g_cam_af_zones[i] = z;
        any = any || (z != 0U);
    }
    return any;
}

/**
 * @brief The camera task: restarts a halted stream, refreshes the readbacks.
 *
 * Runs at Normal priority beside the fleet's tasks; the SCCB traffic it
 * makes is off the sender's slot path (the sender only moves cons).
 *
 * @param argument Unused.
 */
static void berps_camera_task(void const *argument)
{
    uint32_t n = 0U;
    uint32_t seen_chunks = 0U;
    uint32_t still = 0U;
    uint32_t fast_chunks[BERPS_CAM_FAST_PASSES] = {0U}; /* chunk counter at each of the last passes */
    TickType_t fast_tick[BERPS_CAM_FAST_PASSES] = {0U}; /* and the tick it was read at */
    uint32_t fast_i = 0U;                               /* next slot of the two arrays */
    uint32_t fast_seen = 0U;                            /* valid samples in the window */
    uint32_t fast_hold = 0U;                            /* passes until the next fast step may come */
    (void)argument;
    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (g_cam_af_request != 0U)
        {
            uint32_t req = g_cam_af_request;
            g_cam_af_request = 0U;
            if (req == 2U)
            {
                /* release only: the lens goes back to the far end (for an A/B test) */
                g_cam_af_state = (g_cam_af_loaded != 0U && berps_cam_af_cmd(OV5640_AF_CMD_RELEASE))
                                     ? 5U : 4U;
            }
            else
            {
                g_cam_af_state = 1U;
                if (g_cam_af_loaded == 0U && berps_cam_af_load())
                {
                    g_cam_af_loaded = 1U;
                }
                if (g_cam_af_loaded != 0U)
                {
                    g_cam_af_state = 2U;
                    g_cam_af_state = berps_cam_af_focus() ? 3U : 4U;
                }
                else
                {
                    g_cam_af_state = 4U;
                }
            }
        }
        if (g_cam_s.state == BERPS_CAM_STARVED && berps_cam_free() >= BERPS_CAM_REARM_FREE)
        {
            berps_cam_restart();
            g_cam_s.rearms++;
        }
        /* Watchdog: armed but no chunk for 2 s while the ring has room means
           the capture never started (no frame-start edge): restart it. */
        /* (12-01) The same for the discard state: with room in the ring it ends within two
           chunks; if neither a chunk nor a dropped one came for that long, the DMA is silent. */
        if ((g_cam_s.state == BERPS_CAM_RUNNING || g_cam_s.state == BERPS_CAM_DISCARD) &&
            g_cam_s.chunks + g_cam_s.discarded == seen_chunks && berps_cam_free() >= BERPS_CAM_REARM_FREE)
        {
            if (++still >= BERPS_CAM_STALL_PASSES)
            {
                bool full;
                still = 0U;
                NVIC_DisableIRQ(DMA2_Stream1_IRQn);
                NVIC_DisableIRQ(DCMI_IRQn);
                (void)berps_cam_halt(&full);
                NVIC_EnableIRQ(DCMI_IRQn);
                NVIC_EnableIRQ(DMA2_Stream1_IRQn);
                g_cam_s.gap = 1U;
                berps_cam_restart();
                g_cam_s.stalls++;
            }
        }
        else
        {
            still = 0U;
            seen_chunks = g_cam_s.chunks + g_cam_s.discarded;
        }
        {
            /* fast quality step: see BERPS_CAM_FAST_PASSES */
            uint32_t now_chunks = g_cam_s.chunks;
            TickType_t now_tick = xTaskGetTickCount();
            uint32_t budget = g_cam_budget_pkts;
            uint32_t dup = (g_cam_budget_dup == 0U) ? 1U : g_cam_budget_dup;
            if (fast_hold > 0U)
            {
                fast_hold--;
            }
            if (fast_seen >= BERPS_CAM_FAST_PASSES && fast_hold == 0U && g_cam_qs_auto != 0U && budget != 0U &&
                g_cam_s.state == BERPS_CAM_RUNNING)
            {
                /* the slot about to be overwritten holds the sample of BERPS_CAM_FAST_PASSES passes ago */
                uint32_t produced = now_chunks - fast_chunks[fast_i];
                uint32_t dt_ms = (uint32_t)(now_tick - fast_tick[fast_i]) * portTICK_PERIOD_MS;
                /* more packets than the slots of that time carry: produced * dup per (dt / cycle) > budget */
                if ((uint64_t)produced * dup * BERPS_CYCLE_US > (uint64_t)budget * dt_ms * 1000ULL)
                {
                    uint32_t qs = g_cam_qs_want & 0x3FU;
                    uint32_t step;
                    if (qs < BERPS_CAM_QS_MIN)
                    {
                        qs = BERPS_CAM_QS_MIN;
                    }
                    step = (qs / 2U < 1U) ? 1U : qs / 2U;
                    qs = (qs + step > BERPS_CAM_QS_MAX) ? BERPS_CAM_QS_MAX : qs + step;
                    if (qs != (g_cam_qs_want & 0x3FU))
                    {
                        g_cam_qs_want = qs;
                        if (berps_camera_write_reg(0x4407U, (uint8_t)qs))
                        {
                            g_cam_qs_applied = (uint8_t)qs; /* at once: the next frame is already smaller */
                        }
                        g_cam_s.qs_fast++;
                    }
                    fast_hold = BERPS_CAM_FAST_HOLD_PASSES;
                    fast_seen = 0U; /* the window starts anew */
                }
            }
            fast_chunks[fast_i] = now_chunks;
            fast_tick[fast_i] = now_tick;
            fast_i = (fast_i + 1U) % BERPS_CAM_FAST_PASSES;
            if (fast_seen < BERPS_CAM_FAST_PASSES)
            {
                fast_seen++;
            }
        }
        if ((++n % 100U) == 0U) /* once a second: the sensor's own frame length, the quality */
        {
            uint8_t v[5] = {0, 0, 0, 0, 0};
            {
                static uint32_t prev_chunks = 0U;
                static uint32_t prev_halts = 0U;
                uint32_t chunks_now = g_cam_s.chunks;
                uint32_t halts_now = g_cam_s.halts + g_cam_s.discards; /* a discard asks for smaller frames like a halt */
                uint32_t produced = chunks_now - prev_chunks;
                uint32_t new_halts = halts_now - prev_halts;
                uint32_t cps100 = 100000000U / BERPS_CYCLE_US; /* cycles per second, x100 */
                uint32_t budget = g_cam_budget_pkts;
                uint32_t dup = (g_cam_budget_dup == 0U) ? 1U : g_cam_budget_dup;
                prev_chunks = chunks_now;
                prev_halts = halts_now;
                g_cam_s.demand100 = (produced * dup * 10000U) / cps100; /* packets per cycle, x100 */
                g_cam_s.budget = budget;
                g_cam_s.since_halt = (new_halts != 0U) ? 0U
                                     : ((g_cam_s.since_halt < 1000U) ? g_cam_s.since_halt + 1U : 1000U);
                if (g_cam_qs_auto != 0U && budget != 0U)
                {
                    uint32_t qs = g_cam_qs_want & 0x3FU;
                    uint32_t floor_qs = g_cam_qs_floor & 0x3FU;
                    if (qs < BERPS_CAM_QS_MIN) { qs = BERPS_CAM_QS_MIN; }
                    if (floor_qs < BERPS_CAM_QS_MIN) { floor_qs = BERPS_CAM_QS_MIN; }
                    if (new_halts != 0U || g_cam_s.demand100 > budget * BERPS_CAM_FILL_HIGH_PCT)
                    {
                        uint32_t step = (qs / 4U < 1U) ? 1U : qs / 4U; /* coarser, fast: frames shrink roughly with QS */
                        qs = (qs + step > BERPS_CAM_QS_MAX) ? BERPS_CAM_QS_MAX : qs + step;
                        g_cam_s.qs_up++;
                    }
                    else if (g_cam_s.demand100 < budget * BERPS_CAM_FILL_LOW_PCT && g_cam_s.since_halt >= 5U && qs > floor_qs)
                    {
                        qs--; /* finer, slow: one step per quiet second */
                        g_cam_s.qs_down++;
                    }
                    g_cam_qs_want = qs;
                }
            }
            uint32_t qs_raw = g_cam_qs_want & 0x3FU;
            uint8_t qs_want = (uint8_t)((qs_raw < BERPS_CAM_QS_MIN) ? BERPS_CAM_QS_MIN
                                        : (qs_raw > BERPS_CAM_QS_MAX) ? BERPS_CAM_QS_MAX
                                                                       : qs_raw); /* Adafruit's documented range */
            if (qs_want != g_cam_qs_applied && berps_camera_write_reg(0x4407U, qs_want))
            {
                g_cam_qs_applied = qs_want; /* live: the encoder reads 0x4407 per frame, no restart needed */
            }
            (void)berps_camera_read_reg(0x4414U, &v[0]);
            (void)berps_camera_read_reg(0x4415U, &v[1]);
            (void)berps_camera_read_reg(0x4416U, &v[2]);
            (void)berps_camera_read_reg(0x4417U, &v[3]);
            (void)berps_camera_read_reg(0x4407U, &v[4]); /* actual device state, not just g_cam_qs_applied */
            g_cam_s.jpg_len = ((uint32_t)v[0] << 16) | ((uint32_t)v[1] << 8) | v[2];
            g_cam_s.jpg_regs = ((uint32_t)v[3] << 8) | v[4];
        }
    }
}

/**
 * @brief Switch the sensor to 1080p JPEG and start the stream.
 *
 * Stamps the uid key into every ring slot once (bytes 0-3 are never written
 * by the DMA), routes the DCMI pins, adds the MPU region, enables the two
 * interrupts and arms the first capture.
 */
static void berps_camera_stream_start(void)
{
    uint32_t key = berps_uid_key();

#if BERPS_CAM_RES_720P
    berps_camera_write_table(g_ov5640_jpeg_720p, BERPS_CAM_ARRAY_LEN(g_ov5640_jpeg_720p));
#else
    berps_camera_write_table(g_ov5640_jpeg_1080p, BERPS_CAM_ARRAY_LEN(g_ov5640_jpeg_1080p));
#endif
    vTaskDelay(pdMS_TO_TICKS(100)); /* the sensor settles on the new mode */

    berps_cam_mpu();
    for (uint32_t i = 0; i < BERPS_CAM_SLOTS; i++)
    {
        memset(BERPS_CAM_SLOT(i), 0, BERPS_CAM_HDR);
        memcpy(BERPS_CAM_SLOT(i), &key, 4);
    }
    memset(&g_cam_s, 0, sizeof(g_cam_s));

    berps_camera_dcmi_pins();
    HAL_NVIC_SetPriority(DMA2_Stream1_IRQn, BERPS_CAM_IRQ_PRIO, 0);
    HAL_NVIC_SetPriority(DCMI_IRQn, BERPS_CAM_IRQ_PRIO, 0);
    HAL_NVIC_EnableIRQ(DMA2_Stream1_IRQn);
    HAL_NVIC_EnableIRQ(DCMI_IRQn);

    /* The VSYNC pad from a register bit from now on (0x3017 bit 6, output
       enable, is set by ST's common table). */
    {
        uint8_t v = 0;
        if (berps_camera_read_reg(OV5640_REG_PAD_SELECT01, &v))
        {
            (void)berps_camera_write_reg(OV5640_REG_PAD_SELECT01, (uint8_t)(v | OV5640_PAD_VSYNC));
        }
    }
    berps_cam_restart();
    g_cam_s.rearms = 0U;

    {
        uint8_t v[5] = {0, 0, 0, 0, 0};
        static const uint16_t regs[8] = {0x4713U, 0x3821U, 0x4740U, 0x471BU, 0x471DU, 0x460CU, 0x4602U, 0x4603U};
        uint8_t w[8] = {0};
        (void)berps_camera_read_reg(0x4407U, &v[4]);
        g_cam_s.jpg_regs = v[4];
        for (uint32_t i = 0; i < 8U; i++)
        {
            (void)berps_camera_read_reg(regs[i], &w[i]);
        }
        g_cam_s.regs_a = ((uint32_t)w[0] << 24) | ((uint32_t)w[1] << 16) | ((uint32_t)w[2] << 8) | w[3];
        g_cam_s.regs_b = ((uint32_t)w[4] << 24) | ((uint32_t)w[5] << 16) | ((uint32_t)w[6] << 8) | w[7];
    }

    osThreadDef(camTask, berps_camera_task, osPriorityNormal, 0, 384);
    (void)osThreadCreate(osThread(camTask), NULL);
}

void berps_camera_set_budget(uint32_t pkts_per_slot, uint32_t dup)
{
    g_cam_budget_pkts = pkts_per_slot;
    g_cam_budget_dup = dup;
}

bool berps_camera_stream_active(void)
{
    return g_cam_s.state != BERPS_CAM_OFF;
}

uint32_t berps_camera_chunks_ready(void)
{
    uint32_t head = g_cam_s.head; /* one read: the ISR moves it */
    return (head - g_cam_s.cons + BERPS_CAM_SLOTS) % BERPS_CAM_SLOTS;
}

uint8_t *berps_camera_chunk_peek(void)
{
    if (berps_camera_chunks_ready() == 0U)
    {
        return NULL;
    }
    return BERPS_CAM_SLOT(g_cam_s.cons);
}

void berps_camera_chunk_release(void)
{
    if (berps_camera_chunks_ready() == 0U)
    {
        return;
    }
    g_cam_s.cons = (g_cam_s.cons + 1U) % BERPS_CAM_SLOTS; /* the camera task restarts a halted stream */
}

bool berps_camera_probe(void)
{
    uint8_t hi = 0;
    uint8_t lo = 0;

    if (!berps_camera_i2c_up())
    {
        return false;
    }
    if (!berps_camera_read_reg(OV5640_REG_CHIP_ID_H, &hi) ||
        !berps_camera_read_reg(OV5640_REG_CHIP_ID_L, &lo))
    {
        return false;
    }
    g_cam_chip_id = ((uint16_t)hi << 8) | lo;
    return g_cam_chip_id == OV5640_CHIP_ID;
}

void berps_camera_init(void)
{
    if (berps_camera_probe())
    {
        /* Pads back to the data path first: a reflash without a camera power
           cycle inherits the stream's register-driven VSYNC pad, which the
           software reset in the common table does not undo. */
        (void)berps_camera_write_reg(OV5640_REG_PAD_SELECT01, 0x00U);
        (void)berps_camera_write_reg(OV5640_REG_PAD_VALUE01, 0x00U);
        berps_camera_write_table(g_ov5640_common, BERPS_CAM_ARRAY_LEN(g_ov5640_common));
#if BERPS_CAMERA_BENCH
        berps_camera_bench_capture();
#else
        berps_camera_stream_start();
#endif
        for (uint32_t i = 0; i < 16U; i++)
        {
            uint8_t v = 0;
            g_cam_snap[i] = berps_camera_read_reg(g_cam_snap_regs[i], &v) ? v : 0xFFFFU;
        }
    }
}

bool berps_camera_present(void)
{
    return g_cam_chip_id == OV5640_CHIP_ID;
}

uint16_t berps_camera_chip_id(void)
{
    return g_cam_chip_id;
}

#else /* !BERPS_CAMERA: fleet builds carry inert stubs */

void berps_camera_init(void)
{
}

bool berps_camera_present(void)
{
    return false;
}

uint16_t berps_camera_chip_id(void)
{
    return 0;
}

bool berps_camera_probe(void)
{
    return false;
}

void berps_camera_set_budget(uint32_t pkts_per_slot, uint32_t dup)
{
    (void)pkts_per_slot;
    (void)dup;
}

bool berps_camera_stream_active(void)
{
    return false;
}

uint32_t berps_camera_chunks_ready(void)
{
    return 0;
}

uint8_t *berps_camera_chunk_peek(void)
{
    return NULL;
}

void berps_camera_chunk_release(void)
{
}

#endif /* BERPS_CAMERA */
