/****************************************************************************
 * apps/examples/EPDM/mag_test.h
 *
 * Quad RM3100 magnetometer driver header for NuttX (stm32f427-custom)
 * Ported directly from bare-metal EPDM_Quad_MAG_BBM_Test.
 ****************************************************************************/

#ifndef __APPS_EXAMPLES_EPDM_MAG_TEST_H
#define __APPS_EXAMPLES_EPDM_MAG_TEST_H

#include <stdint.h>

/* Initialize GPIOs, SPI3, DWT timer, and probe all 4 RM3100 sensors.
 * fd_uart4: file descriptor for UART4 command/telemetry bus
 * fd_uart7: file descriptor for UART7 debug output (or -1 to use stdout)
 */
int MagTest_Init(int fd_uart4, int fd_uart7);

/* Perform one 4-sensor RM3100 measurement pass and send 48-byte BE packet
 * on UART4 (without the 200 ms inter-sample delay; caller waits with
 * responsive UART4 polling for MAG_LOOP_PERIOD_MS).
 */
void MagTest_SampleAndSend(void);

/* Full loop step matching bare-metal MagTest_Loop() */
void MagTest_Loop(void);

/* Helper to write all bytes reliably to a UART fd */
int epdm_uart_write_all(int fd, const uint8_t *buf, uint16_t len,
                        uint32_t timeout_ms);

/* Monotonic tick helper in milliseconds */
uint32_t epdm_get_tick_ms(void);

#define MAG_LOOP_PERIOD_MS  200u

#endif /* __APPS_EXAMPLES_EPDM_MAG_TEST_H */
