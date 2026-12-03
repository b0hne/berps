/**
 * @file berps_camera.h
 * @brief OV5640 camera module for the prio-0 demo node (bonus track).
 *
 * Self-contained bring-up module, compiled to nothing unless the build
 * sets BERPS_CAMERA=1 (fleet firmware stays bit-identical). Owns its own
 * peripheral init -- I2C2 on PB10/PB11 for SCCB, DCMI + DMA2 Stream1 for the
 * image -- so no CubeMX-generated code is touched and regeneration cannot
 * clobber it.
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
 * @brief Bring up the SCCB link, probe the sensor, run the bench capture.
 *
 * Initializes I2C2 (PB10/PB11, HSI16 kernel clock, 100 kHz) and reads the
 * OV5640 chip-ID registers. Safe to call with no camera wired: the probe
 * fails cleanly and berps_camera_present() stays false. When the sensor
 * answers, it is set up and two QQVGA frames are captured (colour bars, then
 * the live image), about two seconds of blocking; results stay in RAM for an
 * SWD readout. Call from a task: it uses vTaskDelay.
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

/*
 * The JPEG chunk stream (BERPS_CAMERA=1 only). The sensor streams 1920x1080
 * JPEG; the DCMI DMA writes the byte stream straight into a ring of datagram
 * buffers of BERPS_CAM_DGRAM bytes: bytes 0-27 are the sender's (uid key,
 * seq, send stamp, schedule digest), byte 28 is the blob count 0, byte 29 the
 * marker 'C', 30-31 the VSYNC count, 32-33 a running chunk counter (13 bits)
 * with bit 13 = bytes were lost before this chunk, 34-35 the JPEG byte count,
 * 36 onward the JPEG bytes. The stream is continuous: the receiver splits it
 * at the JPEG markers (SOI, EOI) and drops what a gap cut. The sender takes
 * chunks oldest first and releases each after a successful sendto; the ring
 * reuses a slot only when the frame has certainly left the ETH TX ring
 * (ETH_TX_DESC_CNT + 1 slots later).
 */
#define BERPS_CAM_DGRAM 1472U      /* one full MTU frame, as BERPS_TEST_CHUNK */
#define BERPS_CAM_HDR 36U          /* sender header 28 + camera header 8 */
#define BERPS_CAM_PAYLOAD (BERPS_CAM_DGRAM - BERPS_CAM_HDR) /* 1436 JPEG bytes */

/**
 * @brief Is the JPEG stream running (sensor in JPEG mode, DCMI armed)?
 * @return true while chunks can arrive; false before the stream starts and
 *         after a fatal DMA or DCMI error stopped it.
 */
bool berps_camera_stream_active(void);

/**
 * @brief Tell the stream how many packets a slot may carry.
 *
 * Called by the sender each slot with the load table's value for this node
 * and the number of sends per chunk. The camera task's quality controller
 * keeps the stream's demand under that budget.
 *
 * @param pkts_per_slot Packets the sender may send in one slot.
 * @param dup           Sends per chunk (BERPS_CAM_DUP_SEND).
 */
void berps_camera_set_budget(uint32_t pkts_per_slot, uint32_t dup);

/**
 * @brief Chunks that are complete and not yet taken by the sender.
 * @return The count, 0 when the ring is empty.
 */
uint32_t berps_camera_chunks_ready(void);

/**
 * @brief The oldest ready chunk, a BERPS_CAM_DGRAM-byte datagram buffer.
 *
 * Bytes 0-3 carry the uid key, 28-35 the camera header; the caller stamps
 * 4-27 and hands the buffer to sendto. Call berps_camera_chunk_release()
 * after a successful send; a failed send leaves the chunk for the next slot.
 *
 * @return Buffer pointer, or NULL when nothing is ready.
 */
uint8_t *berps_camera_chunk_peek(void);

/**
 * @brief Release the chunk returned by the last berps_camera_chunk_peek().
 */
void berps_camera_chunk_release(void);

#endif /* BERPS_CAMERA_H */
