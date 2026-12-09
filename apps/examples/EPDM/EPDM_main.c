/****************************************************************************
 * apps/examples/EPDM/EPDM_main.c
 *
 * UART4 START/STOP/MSN handshake and RM3100 quad-magnetometer streaming app
 * Target: STM32F427VIT6 (NuttX stm32f427-custom)
 * Exact conversion from bare-metal EPDM_Quad_MAG_BBM_Test.
 *
 * Hardware Mapping:
 *   SPI3  : PC10 SCK, PC11 MISO, PC12 MOSI - Shared RM3100 bus
 *   CS    : PB0 / PB1 / PB2 / PB10
 *   EN    : PD11 / PD10 / PD9 / PD8
 *   DRDY  : PD7 / PD6 / PD5 / PD4
 *   UART4 : PA0 TX, PA1 RX  - Command input, handshake, and 48B telemetry stream
 *   UART7 : PE7 RX, PE8 TX  - Magnetometer diagnostics and measurement output
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <termios.h>
#include <poll.h>

#include "mag_test.h"

/* ================================================================== */
/*  Dynamic STM32 /dev/ttySx Path Resolver                            */
/* ================================================================== */

static int get_stm32_uart_devpath(int uart_num, char *out, size_t out_len)
{
  static const uint8_t enabled[9] =
  {
    0,
#ifdef CONFIG_STM32_USART1_SERIALDRIVER
    1,
#else
    0,
#endif
#ifdef CONFIG_STM32_USART2_SERIALDRIVER
    1,
#else
    0,
#endif
#ifdef CONFIG_STM32_USART3_SERIALDRIVER
    1,
#else
    0,
#endif
#ifdef CONFIG_STM32_UART4_SERIALDRIVER
    1,
#else
    0,
#endif
#ifdef CONFIG_STM32_UART5_SERIALDRIVER
    1,
#else
    0,
#endif
#ifdef CONFIG_STM32_USART6_SERIALDRIVER
    1,
#else
    0,
#endif
#ifdef CONFIG_STM32_UART7_SERIALDRIVER
    1,
#else
    0,
#endif
#ifdef CONFIG_STM32_UART8_SERIALDRIVER
    1,
#else
    0,
#endif
  };

  int console_uart = 0;
#if defined(CONFIG_USART1_SERIAL_CONSOLE)
  console_uart = 1;
#elif defined(CONFIG_USART2_SERIAL_CONSOLE)
  console_uart = 2;
#elif defined(CONFIG_USART3_SERIAL_CONSOLE)
  console_uart = 3;
#elif defined(CONFIG_UART4_SERIAL_CONSOLE)
  console_uart = 4;
#elif defined(CONFIG_UART5_SERIAL_CONSOLE)
  console_uart = 5;
#elif defined(CONFIG_USART6_SERIAL_CONSOLE)
  console_uart = 6;
#elif defined(CONFIG_UART7_SERIAL_CONSOLE)
  console_uart = 7;
#elif defined(CONFIG_UART8_SERIAL_CONSOLE)
  console_uart = 8;
#endif

  if (uart_num < 1 || uart_num > 8 || !enabled[uart_num])
    {
      return -1;
    }

  int minor = 0;
#ifndef CONFIG_STM32_SERIAL_DISABLE_REORDERING
  if (console_uart > 0)
    {
      if (uart_num == console_uart)
        {
          snprintf(out, out_len, "/dev/ttyS0");
          return 0;
        }
      minor = 1;
    }
#endif

  for (int i = 1; i <= 8; i++)
    {
      if (!enabled[i])
        {
          continue;
        }
#ifndef CONFIG_STM32_SERIAL_DISABLE_REORDERING
      if (i == console_uart)
        {
          continue;
        }
#endif
      if (i == uart_num)
        {
          snprintf(out, out_len, "/dev/ttyS%d", minor);
          return 0;
        }
      minor++;
    }

  return -1;
}

static int uart_open_raw_115200(const char *devpath)
{
  struct termios t;
  int fd = open(devpath, O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (fd < 0)
    {
      return -1;
    }

  if (tcgetattr(fd, &t) == 0)
    {
      cfsetispeed(&t, B115200);
      cfsetospeed(&t, B115200);
      t.c_cflag     = CS8 | CREAD | CLOCAL;
      t.c_iflag     = 0;
      t.c_oflag     = 0;
      t.c_lflag     = 0;
      t.c_cc[VMIN]  = 0;
      t.c_cc[VTIME] = 0;
      tcsetattr(fd, TCSANOW, &t);
    }

  tcflush(fd, TCIOFLUSH);
  return fd;
}

/* ================================================================== */
/*  UART4 Handshake & Command State (matches bare-metal main.c)       */
/* ================================================================== */

static char    uart4_ascii[8];
static uint8_t uart4_ascii_len        = 0u;

static uint8_t mag_stream_enabled     = 0u;
static uint8_t uart4_ack_pending      = 0u;
static uint8_t uart4_hs_done          = 0u;
static uint8_t uart4_hs_reply_pending = 0u;
static uint8_t uart4_stop_log_pending = 0u;
static uint8_t uart4_hs_idx           = 0u;

static void epdm_diag_log(int fd_uart7, const char *msg)
{
  size_t len = strlen(msg);
  if (len == 0u)
    {
      return;
    }

  if (fd_uart7 >= 0)
    {
      epdm_uart_write_all(fd_uart7, (const uint8_t *)msg, (uint16_t)len, 100u);
    }
  else
    {
      fwrite(msg, 1, len, stdout);
      fflush(stdout);
    }
}

static void epdm_ascii_reset(void)
{
  uart4_ascii_len = 0u;
  memset(uart4_ascii, 0, sizeof(uart4_ascii));
}

static void epdm_process_uart4_byte(uint8_t rx_byte)
{
  const char received_char = (char)rx_byte;

  /* Always detect "MSN" handshake (even on retries) and reply "MSN" */
  uint8_t hs_just_completed = 0u;
  if ((uart4_hs_idx == 0u && received_char == 'M') ||
      (uart4_hs_idx == 1u && received_char == 'S'))
    {
      uart4_hs_idx++;
    }
  else if (uart4_hs_idx == 2u && received_char == 'N')
    {
      uart4_hs_idx           = 0u;
      uart4_hs_done          = 1u;
      uart4_hs_reply_pending = 1u;
      epdm_ascii_reset();
      hs_just_completed      = 1u;
    }
  else
    {
      uart4_hs_idx = (received_char == 'M') ? 1u : 0u;
    }

  if (hs_just_completed != 0u)
    {
      /* Do not feed the 'N' of "MSN" into uart4_ascii */
      return;
    }

  if (rx_byte == 0xEAu)
    {
      mag_stream_enabled = 1u;
      uart4_ack_pending  = 1u;
      epdm_ascii_reset();
      return;
    }

  /* CR or LF clears the sliding ASCII command window */
  if ((received_char == '\r') || (received_char == '\n'))
    {
      epdm_ascii_reset();
      return;
    }

  /* Push printable/ASCII bytes into sliding 7-char command window */
  if (uart4_ascii_len < (sizeof(uart4_ascii) - 1u))
    {
      uart4_ascii[uart4_ascii_len++] = received_char;
      uart4_ascii[uart4_ascii_len]   = '\0';
    }
  else
    {
      memmove(uart4_ascii, uart4_ascii + 1, sizeof(uart4_ascii) - 2u);
      uart4_ascii[sizeof(uart4_ascii) - 2u] = received_char;
      uart4_ascii[sizeof(uart4_ascii) - 1u] = '\0';
    }

  if (strstr(uart4_ascii, "START") != NULL)
    {
      mag_stream_enabled = 1u;
      uart4_ack_pending  = 1u;
      epdm_ascii_reset();
    }
  else if (strstr(uart4_ascii, "STOP") != NULL)
    {
      if (mag_stream_enabled != 0u)
        {
          uart4_stop_log_pending = 1u;
        }
      mag_stream_enabled = 0u;
      epdm_ascii_reset();
    }
}

static void epdm_service_uart4(int fd_uart4, int fd_uart7)
{
  uint8_t rx_chunk[32];
  ssize_t n;

  while ((n = read(fd_uart4, rx_chunk, sizeof(rx_chunk))) > 0)
    {
      for (ssize_t i = 0; i < n; i++)
        {
          epdm_process_uart4_byte(rx_chunk[i]);
        }
    }

  /* Reply once per drained burst so duplicate "MSN" retries during init coalesce cleanly */
  if (uart4_hs_reply_pending != 0u)
    {
      static const uint8_t hs_reply[3] = { 'M', 'S', 'N' };
      uart4_hs_reply_pending = 0u;
      epdm_uart_write_all(fd_uart4, hs_reply, 3u, 50u);
      epdm_diag_log(fd_uart7, "[EPDM] UART4 RX 'MSN' -> replied 'MSN'\r\n");
    }

  /* Send single 4-byte EPDM header (45 50 44 4D) at start of stream */
  if (uart4_ack_pending != 0u)
    {
      uart4_ack_pending = 0u;
      if (mag_stream_enabled != 0u)
        {
          static const uint8_t epdm_hdr[4] = { 'E', 'P', 'D', 'M' };
          epdm_uart_write_all(fd_uart4, epdm_hdr, 4u, 100u);
          epdm_diag_log(fd_uart7,
                        "[EPDM] UART4 RX START -> streaming 'EPDM' + 48B samples\r\n");
        }
    }

  if (uart4_stop_log_pending != 0u)
    {
      static const uint8_t epdm_ftr5[10] =
      {
        0xFFu, 0xD9u, 0xFFu, 0xD9u, 0xFFu, 0xD9u, 0xFFu, 0xD9u, 0xFFu, 0xD9u
      };
      uart4_stop_log_pending = 0u;
      epdm_uart_write_all(fd_uart4, epdm_ftr5, 10u, 100u);
      epdm_diag_log(fd_uart7,
                    "[EPDM] UART4 RX STOP -> sent 5x FF D9, streaming paused\r\n");
    }
}

/* ================================================================== */
/*  Application Entry Point                                           */
/* ================================================================== */

int main(int argc, FAR char *argv[])
{
  char uart4_path[16];
  char uart7_path[16];
  int  fd_uart4 = -1;
  int  fd_uart7 = -1;

  (void)argc;
  (void)argv;
  (void)uart4_hs_done;

  /* Reset state in case app is restarted */
  epdm_ascii_reset();
  mag_stream_enabled     = 0u;
  uart4_ack_pending      = 0u;
  uart4_hs_done          = 0u;
  uart4_hs_reply_pending = 0u;
  uart4_stop_log_pending = 0u;
  uart4_hs_idx           = 0u;

  /* Open UART7 for diagnostics unless UART7 is already the serial console */
#ifndef CONFIG_UART7_SERIAL_CONSOLE
  if (get_stm32_uart_devpath(7, uart7_path, sizeof(uart7_path)) == 0)
    {
      fd_uart7 = uart_open_raw_115200(uart7_path);
    }
#else
  (void)uart7_path;
#endif

  /* Open UART4 for MSN_BUS commands and binary telemetry stream */
  if (get_stm32_uart_devpath(4, uart4_path, sizeof(uart4_path)) < 0)
    {
      epdm_diag_log(fd_uart7, "[EPDM] FATAL: UART4 is not enabled in NuttX config!\r\n");
      return -1;
    }

  fd_uart4 = uart_open_raw_115200(uart4_path);
  if (fd_uart4 < 0)
    {
      char err_msg[96];
      snprintf(err_msg, sizeof(err_msg),
               "[EPDM] FATAL: open(%s) failed: %d (%s)\r\n",
               uart4_path, errno, strerror(errno));
      epdm_diag_log(fd_uart7, err_msg);
      if (fd_uart7 >= 0)
        {
          close(fd_uart7);
        }
      return -1;
    }

  {
    char open_msg[96];
    snprintf(open_msg, sizeof(open_msg),
             "[EPDM] UART4 opened on %s (fd=%d) @ 115200\r\n",
             uart4_path, fd_uart4);
    epdm_diag_log(fd_uart7, open_msg);
  }

  /* Initialize the RM3100 quad-mag driver (startup diagnostics via UART7) */
  if (MagTest_Init(fd_uart4, fd_uart7) < 0)
    {
      close(fd_uart4);
      if (fd_uart7 >= 0)
        {
          close(fd_uart7);
        }
      return -1;
    }

  /* Infinite loop — mirrors bare-metal main() */
  while (1)
    {
      epdm_service_uart4(fd_uart4, fd_uart7);

      if (mag_stream_enabled != 0u)
        {
          MagTest_SampleAndSend();

          /* Wait MAG_LOOP_PERIOD_MS (200 ms) while remaining immediately
           * responsive to UART4 "MSN" / "STOP" / "START" / 0xEA commands.
           */
          uint32_t wait_start = epdm_get_tick_ms();
          while (mag_stream_enabled != 0u)
            {
              uint32_t elapsed = (uint32_t)(epdm_get_tick_ms() - wait_start);
              if (elapsed >= MAG_LOOP_PERIOD_MS)
                {
                  break;
                }

              int rem = (int)(MAG_LOOP_PERIOD_MS - elapsed);
              struct pollfd pfd;
              pfd.fd      = fd_uart4;
              pfd.events  = POLLIN;
              pfd.revents = 0;

              int pret = poll(&pfd, 1, rem > 20 ? 20 : rem);
              if (pret > 0 && (pfd.revents & POLLIN))
                {
                  epdm_service_uart4(fd_uart4, fd_uart7);
                }
            }
        }
      else
        {
          struct pollfd pfd;
          pfd.fd      = fd_uart4;
          pfd.events  = POLLIN;
          pfd.revents = 0;
          poll(&pfd, 1, 10);
        }
    }

  return 0;
}
