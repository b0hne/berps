/**
 * @file berps_camera.h
 * @brief OV5640 camera module for the prio-0 demo node (bonus track).
 *
 * Self-contained bring-up module, compiled to nothing unless the build
 * sets BERPS_CAMERA=1 (fleet firmware stays bit-identical). Owns its own
 * peripheral init -- I2C2 on PB10/PB11 for SCCB now, DCMI+DMA later -- so
 * no CubeMX-generated code is touched and regeneration cannot clobber it.
 *
 * Wiring (verified against berps.ioc 2026-08-27): SCCB SCL=PB10 SDA=PB11
 * (I2C2, AF4); DCMI D0-D7 = PC6 PC7 PC8 PC9 PC11 PB6 PB8 PB9, PIXCLK=PA6,
 * HSYNC=PA4, VSYNC=PG9; XCLK from the breakout's onboard 24 MHz oscillator
 * (jumper set to internal). The SCCB hello-world needs only 3V3, GND,
 * PB10, PB11.
 */
#ifndef BERPS_CAMERA_H
#define BERPS_CAMERA_H

#include <stdint.h>
#include <stdbool.h>

#ifndef BERPS_CAMERA
#define BERPS_CAMERA 0 /* build knob: 0 = module compiles to stubs */
#endif

/**
 * @brief Bring up the SCCB link and probe the sensor.
 *
 * Initializes I2C2 (PB10/PB11, HSI16 kernel clock, 100 kHz) and reads the
 * OV5640 chip-ID registers. Safe to call with no camera wired: the probe
 * fails cleanly and berps_camera_present() stays false. Idempotent.
 */
void berps_camera_init(void);

/**
 * @brief Did the last probe find an OV5640 on the bus?
 * @return true once a probe has read chip id 0x5640.
 */
bool berps_camera_present(void);

/**
 * @brief Chip id from the last probe.
 * @return 0x5640 on success, 0 if never probed successfully.
 */
uint16_t berps_camera_chip_id(void);

/**
 * @brief Re-run the SCCB probe (e.g. after wiring at a live bench).
 * @return true if the sensor answered with the expected id.
 */
bool berps_camera_probe(void);

#endif /* BERPS_CAMERA_H */
