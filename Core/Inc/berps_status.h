#ifndef BERPS_STATUS_H
#define BERPS_STATUS_H

#define STATUS_PORT 3192

/* Introspection request grammar, shared by both transports:
   UDP  — any datagram to :3192 requests the summary line.
   UART — the single character 's' requests the same line.
   The reply always leaves by the transport the request came in on. */
#define BERPS_STATUS_UART_REQ 's'

/**
 * @brief Arm single-byte interrupt reception on the debug UART.
 *
 * Call once after MX_USART2_UART_Init(). The RX callback re-arms itself,
 * so reception stays active from then on. Requires the USART2 global
 * interrupt to be enabled in the NVIC.
 */
void berps_status_uart_rx_init(void);

/**
 * @brief Status task: answers introspection requests on UDP :3192 and UART.
 *
 * Replies with one key=value text line (the same serializer for both
 * transports). UDP replies are staggered by announce rank x 2 ms so a
 * broadcast query does not make the whole fleet answer in the same instant.
 *
 * @param argument Unused CMSIS-RTOS task argument.
 */
void berps_status_task(void const *argument);

#endif
