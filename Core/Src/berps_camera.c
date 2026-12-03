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
 */
#include "berps_camera.h"

#if BERPS_CAMERA

#include "main.h" /* HAL */

#define OV5640_SCCB_ADDR 0x78U   /* 8-bit write address (0x3C << 1) */
#define OV5640_REG_CHIP_ID_H 0x300AU
#define OV5640_REG_CHIP_ID_L 0x300BU
#define OV5640_CHIP_ID 0x5640U

/* RM0410 table "I2C_TIMINGR" example: 16 MHz kernel clock, 100 kHz,
   analog filter on: PRESC=3, SCLDEL=4, SDADEL=2, SCLH=0x0F, SCLL=0x13. */
#define BERPS_CAM_I2C_TIMING 0x30420F13U

static I2C_HandleTypeDef g_cam_i2c;
static bool g_cam_i2c_up = false;
static uint16_t g_cam_chip_id = 0;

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
    (void)berps_camera_probe();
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

#endif /* BERPS_CAMERA */
