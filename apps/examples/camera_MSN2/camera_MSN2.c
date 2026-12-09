/****************************************************************************
 * apps/examples/camera_MSN2/camera_MSN2.c
 *
 * Dual OpenMV Pure UART Handshake & Transfer for NuttX (stm32f427-custom)
 * Exact conversion from bare-metal CAM_Board_Test.
 *
 * MCU: STM32F427VIT6
 *
 * Hardware Mapping:
 *   USART2 (PA2 TX, PA3 RX) : Debug Terminal (115200 8N1)
 *   USART3 (PD8 TX, PD9 RX) : RGB OpenMV Handshake + Pure UART JPEG Data
 *   UART7  (PE8 TX, PE7 RX) : NIR OpenMV Handshake + Pure UART JPEG Data
 *   UART4  (PA0 TX, PA1 RX) : CMD RX (0xCA/CAM/SNAP) & Raw JPEG Out 1
 *   USART6 (PC6 TX, PC7 RX) : CMD RX (0xCA/CAM/SNAP) & Raw JPEG Out 2
 *   PB4    (ENABLE_Pin)     : Driven HIGH on boot to power on H7 OpenMVs
 *   PC9    (SPI3_CS_PIN)    : Driven HIGH (idle)
 *   PE3    (SPI4_CS_PIN)    : Driven HIGH (idle)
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
#include <time.h>

/* Kernel-exported STM32 flat-build GPIO APIs */

extern int  stm32_configgpio(uint32_t cfgset);
extern void stm32_gpiowrite(uint32_t pinset, bool value);

/* STM32F4 20-bit GPIO pinset encoding (mirrors arch/arm/src/stm32/stm32_gpio.h) */

#define CAM_GPIO_OUTPUT        (1u << 18)
#define CAM_GPIO_SPEED_2MHz    (0u << 10)
#define CAM_GPIO_SPEED_50MHz   (2u << 10)
#define CAM_GPIO_PUSHPULL      (0u)
#define CAM_GPIO_OUTPUT_SET    (1u << 8)
#define CAM_GPIO_OUTPUT_CLEAR  (0u)

#define CAM_GPIO_PORTB         (1u << 4)
#define CAM_GPIO_PORTC         (2u << 4)
#define CAM_GPIO_PORTE         (4u << 4)

#define GPIO_ENABLE_PIN        (CAM_GPIO_OUTPUT | CAM_GPIO_PUSHPULL | \
                                CAM_GPIO_SPEED_2MHz | CAM_GPIO_OUTPUT_SET | \
                                CAM_GPIO_PORTB | 4u)
#define GPIO_SPI3_CS_PIN       (CAM_GPIO_OUTPUT | CAM_GPIO_PUSHPULL | \
                                CAM_GPIO_SPEED_50MHz | CAM_GPIO_OUTPUT_SET | \
                                CAM_GPIO_PORTC | 9u)
#define GPIO_SPI4_CS_PIN       (CAM_GPIO_OUTPUT | CAM_GPIO_PUSHPULL | \
                                CAM_GPIO_SPEED_50MHz | CAM_GPIO_OUTPUT_SET | \
                                CAM_GPIO_PORTE | 3u)

/* ================================================================== */
/*  Protocol & Buffer Constants (exact match to CAM_Board_Test)       */
/* ================================================================== */

#define CAM_CMD_BYTE          0xCAu
#define MAX_IMAGE_SIZE        30000u
#define EXTRA_SYNC_PAD        32u

#define SNAP_MAX_ATTEMPTS     12
#define SNAP_TIMEOUT_MS       2000u
#define IMG_TOTAL_TIMEOUT_MS  20000u
#define IMG_BYTE_TIMEOUT_MS   3000u
#define TX_OUT_TIMEOUT_MS     30000u
#define INTER_CAM_DELAY_US    2000000u  /* 2.0 s gap between RGB and NIR for clean OBC partition switch */

/* ================================================================== */
/*  Static Buffers (kept off the task stack)                          */
/* ================================================================== */

static uint8_t  uart_rx_image_buffer[MAX_IMAGE_SIZE + EXTRA_SYNC_PAD];
static uint32_t packet_counter = 0;
static int      g_fd_usart2    = -1;    /* Debug terminal (-1 => stdout) */

/* ================================================================== */
/*  Monotonic Millisecond Timer                                       */
/* ================================================================== */

static uint32_t get_tick_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL +
                    (uint64_t)ts.tv_nsec / 1000000ULL);
}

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

/* ================================================================== */
/*  UART Helpers (115200 8N1 raw, non-blocking)                       */
/* ================================================================== */

static int uart_open_and_configure(const char *devpath)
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

static void uart_flush_rx(int fd)
{
  uint8_t dump[64];
  if (fd < 0)
    {
      return;
    }

  while (read(fd, dump, sizeof(dump)) > 0)
    {
    }

  tcflush(fd, TCIFLUSH);
}

static int uart_write_all(int fd, const uint8_t *buf, size_t len,
                          uint32_t timeout_ms)
{
  size_t sent = 0;
  uint32_t start_ms = get_tick_ms();

  if (fd < 0 || buf == NULL || len == 0)
    {
      return -1;
    }

  while (sent < len)
    {
      ssize_t n = write(fd, &buf[sent], len - sent);
      if (n > 0)
        {
          sent += (size_t)n;
        }
      else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        {
          if ((uint32_t)(get_tick_ms() - start_ms) >= timeout_ms)
            {
              return -1;
            }
          usleep(500);
        }
      else
        {
          return -1;
        }
    }

  return 0;
}

static void UART2_Debug_Print(const char *msg)
{
  size_t len = strlen(msg);
  if (len == 0)
    {
      return;
    }

  if (g_fd_usart2 >= 0)
    {
      uart_write_all(g_fd_usart2, (const uint8_t *)msg, len, 1000u);
    }
  else
    {
      fwrite(msg, 1, len, stdout);
      fflush(stdout);
    }
}

/* ================================================================== */
/*  Fetch_Camera_Image (Pure UART Handshake & Transfer)               */
/*    1. Send "SNAP" (up to 12 retries, 2.0 s each)                   */
/*    2. Receive clean ASCII decimal payload_size (>= 100 B)          */
/*    3. Send "READY"                                                 */
/*    4. Receive payload_size bytes over UART (retry once if 0 B RX)  */
/*    5. Align on JPEG SOI (FF D8) & forward to UART4 + USART6        */
/* ================================================================== */

static void Fetch_Camera_Image(const char *cam_name,
                               int fd_cam,
                               int fd_uart4,
                               int fd_usart6)
{
  char     uart_rx_buf[16];
  char     debug_msg[160];
  uint8_t  ch = 0;

  snprintf(debug_msg, sizeof(debug_msg), "\r\n[%s] Requesting Image...\r\n",
           cam_name);
  UART2_Debug_Print(debug_msg);

  if (fd_cam < 0)
    {
      snprintf(debug_msg, sizeof(debug_msg),
               "[%s] Error: Camera UART not available.\r\n", cam_name);
      UART2_Debug_Print(debug_msg);
      return;
    }

  for (int xfer_try = 1; xfer_try <= 2; xfer_try++)
    {
      uint32_t payload_size = 0;

      /* Retry SNAP up to SNAP_MAX_ATTEMPTS times so OpenMV catches it right after PB4/PB12 boot */
      for (int attempt = 1; attempt <= SNAP_MAX_ATTEMPTS && payload_size == 0; attempt++)
        {
          uart_flush_rx(fd_cam);

          /* 1. HANDSHAKE: Send "SNAP" command over UART to OpenMV */
          uart_write_all(fd_cam, (const uint8_t *)"SNAP", 4u, 1000u);

          /* 2. HANDSHAKE: Receive a clean digits-only payload size line over UART */
          memset(uart_rx_buf, 0, sizeof(uart_rx_buf));
          int idx = 0;
          bool line_has_bad = false;
          uint32_t line_start = get_tick_ms();

          while ((uint32_t)(get_tick_ms() - line_start) < SNAP_TIMEOUT_MS)
            {
              struct pollfd pfd;
              pfd.fd      = fd_cam;
              pfd.events  = POLLIN;
              pfd.revents = 0;

              int pret = poll(&pfd, 1, 20);
              if (pret > 0 && (pfd.revents & POLLIN))
                {
                  while (read(fd_cam, &ch, 1) == 1)
                    {
                      if (ch == '\n' || ch == '\r')
                        {
                          if (idx > 0 && !line_has_bad)
                            {
                              uart_rx_buf[idx] = '\0';
                              uint32_t sz = (uint32_t)atoi(uart_rx_buf);
                              if (sz >= 100u && sz < MAX_IMAGE_SIZE)
                                {
                                  payload_size = sz;
                                  goto line_done;
                                }
                            }
                          /* Reject noisy/boot lines and reset for the next line */
                          idx = 0;
                          line_has_bad = false;
                          memset(uart_rx_buf, 0, sizeof(uart_rx_buf));
                        }
                      else if (ch >= '0' && ch <= '9')
                        {
                          if (idx < (int)(sizeof(uart_rx_buf) - 1u))
                            {
                              uart_rx_buf[idx++] = (char)ch;
                            }
                          else
                            {
                              line_has_bad = true;
                            }
                        }
                      else if (ch != ' ' && ch != '\t')
                        {
                          line_has_bad = true;
                        }
                    }
                }
            }

line_done:
          if (payload_size == 0)
            {
              snprintf(debug_msg, sizeof(debug_msg),
                       "[%s] No size response yet (attempt %d/%d)...\r\n",
                       cam_name, attempt, SNAP_MAX_ATTEMPTS);
              UART2_Debug_Print(debug_msg);
            }
        }

      /* Safety check against buffer overflow or timeout */
      if (payload_size == 0 || payload_size >= MAX_IMAGE_SIZE)
        {
          snprintf(debug_msg, sizeof(debug_msg),
                   "[%s] Error: Invalid size %lu bytes.\r\n",
                   cam_name, (unsigned long)payload_size);
          UART2_Debug_Print(debug_msg);
          return;
        }

      snprintf(debug_msg, sizeof(debug_msg),
               "[%s] Expecting %lu bytes via UART ring buffer (try %d/2). Sending READY...\r\n",
               cam_name, (unsigned long)payload_size, xfer_try);
      UART2_Debug_Print(debug_msg);

      /* 3. HANDSHAKE: Clear buffer and send "READY" via UART */
      memset(uart_rx_image_buffer, 0, payload_size + EXTRA_SYNC_PAD);
      uart_flush_rx(fd_cam);
      uart_write_all(fd_cam, (const uint8_t *)"READY", 5u, 1000u);

      /* 4. DATA TRANSFER: Read full JPEG payload from UART driver RX buffer */
      uint32_t rx_count = 0;
      uint32_t rx_start = get_tick_ms();
      uint32_t last_rx  = rx_start;

      while (rx_count < payload_size &&
             (uint32_t)(get_tick_ms() - rx_start) < IMG_TOTAL_TIMEOUT_MS)
        {
          struct pollfd pfd;
          pfd.fd      = fd_cam;
          pfd.events  = POLLIN;
          pfd.revents = 0;

          int pret = poll(&pfd, 1, 100);
          if (pret > 0 && (pfd.revents & POLLIN))
            {
              ssize_t n = read(fd_cam,
                               &uart_rx_image_buffer[rx_count],
                               payload_size - rx_count);
              if (n > 0)
                {
                  rx_count += (uint32_t)n;
                  last_rx   = get_tick_ms();
                }
            }
          else if ((uint32_t)(get_tick_ms() - last_rx) >= IMG_BYTE_TIMEOUT_MS)
            {
              break;
            }
        }

      /* Search received buffer for JPEG SOI (FF D8) and last EOI (FF D9) */
      int soi_offset = -1;
      uint32_t eoi_end = 0;
      for (uint32_t k = 0; k + 1u < rx_count; k++)
        {
          if (soi_offset < 0)
            {
              if (uart_rx_image_buffer[k] == 0xFFu &&
                  uart_rx_image_buffer[k + 1u] == 0xD8u)
                {
                  soi_offset = (int)k;
                }
            }
          else if (uart_rx_image_buffer[k] == 0xFFu &&
                   uart_rx_image_buffer[k + 1u] == 0xD9u)
            {
              eoi_end = k + 2u;
            }
        }

      /* 5. Output Results & Forward JPEG to UART4 & USART6 */
      if (rx_count == payload_size)
        {
          snprintf(debug_msg, sizeof(debug_msg),
                   "[%s] UART Image Transfer Complete (%lu B, dropped=0)!\r\n",
                   cam_name, (unsigned long)rx_count);
          UART2_Debug_Print(debug_msg);

          /* Dump the first 24 bytes to USART2 debug terminal */
          UART2_Debug_Print("First 24 bytes: ");
          for (uint32_t k = 0; k < 24u && k < rx_count; k++)
            {
              snprintf(debug_msg, sizeof(debug_msg), "%02X ",
                       uart_rx_image_buffer[k]);
              UART2_Debug_Print(debug_msg);
            }
          UART2_Debug_Print("\r\n");

          static const uint8_t k_eoi5[10] =
          {
            0xFFu, 0xD9u, 0xFFu, 0xD9u, 0xFFu, 0xD9u, 0xFFu, 0xD9u, 0xFFu, 0xD9u
          };

          if (soi_offset >= 0)
            {
              uint8_t *jpeg_start = &uart_rx_image_buffer[soi_offset];
              uint32_t valid_len  = payload_size - (uint32_t)soi_offset;
              bool has_tail_eoi = (valid_len >= 2u &&
                                   jpeg_start[valid_len - 2u] == 0xFFu &&
                                   jpeg_start[valid_len - 1u] == 0xD9u);
              const uint8_t *ftr = has_tail_eoi ? &k_eoi5[2] : k_eoi5;
              uint16_t ftr_len   = has_tail_eoi ? 8u : 10u;

              snprintf(debug_msg, sizeof(debug_msg),
                       "Valid JPEG Detected at offset %d! End bytes: %02X %02X. "
                       "Forwarding via UART4 & UART6 (+5x FF D9)...\r\n",
                       soi_offset,
                       (valid_len >= 2u) ? jpeg_start[valid_len - 2u] : 0u,
                       (valid_len >= 1u) ? jpeg_start[valid_len - 1u] : 0u);
              UART2_Debug_Print(debug_msg);

              /* TRANSMIT OUT: Clean aligned JPEG payload + 5x FF D9 to UART4 */
              uart_write_all(fd_uart4, jpeg_start, valid_len, TX_OUT_TIMEOUT_MS);
              uart_write_all(fd_uart4, ftr, ftr_len, TX_OUT_TIMEOUT_MS);

              /* TRANSMIT OUT: Clean aligned JPEG payload + 5x FF D9 to USART6 */
              uart_write_all(fd_usart6, jpeg_start, valid_len, TX_OUT_TIMEOUT_MS);
              uart_write_all(fd_usart6, ftr, ftr_len, TX_OUT_TIMEOUT_MS);

              UART2_Debug_Print("UART4 & UART6 Transfer Complete.\r\n");
            }
          else
            {
              UART2_Debug_Print(
                "WARNING: FF D8 not found in UART payload! Forwarding raw buffer anyway...\r\n");
              uart_write_all(fd_uart4, uart_rx_image_buffer, payload_size,
                             TX_OUT_TIMEOUT_MS);
              uart_write_all(fd_uart4, k_eoi5, 10u, TX_OUT_TIMEOUT_MS);
              uart_write_all(fd_usart6, uart_rx_image_buffer, payload_size,
                             TX_OUT_TIMEOUT_MS);
              uart_write_all(fd_usart6, k_eoi5, 10u, TX_OUT_TIMEOUT_MS);
            }
          return;
        }
      else if (rx_count > 0u && soi_offset >= 0 && eoi_end > (uint32_t)soi_offset)
        {
          static const uint8_t k_extra_eoi4[8] =
          {
            0xFFu, 0xD9u, 0xFFu, 0xD9u, 0xFFu, 0xD9u, 0xFFu, 0xD9u
          };
          uint8_t *jpeg_start = &uart_rx_image_buffer[soi_offset];
          uint32_t valid_len  = eoi_end - (uint32_t)soi_offset;

          snprintf(debug_msg, sizeof(debug_msg),
                   "[%s] Recovered complete JPEG (%lu B) despite size mismatch (%lu / %lu bytes). "
                   "Forwarding via UART4 & UART6 (+5x FF D9)...\r\n",
                   cam_name, (unsigned long)valid_len,
                   (unsigned long)rx_count, (unsigned long)payload_size);
          UART2_Debug_Print(debug_msg);

          uart_write_all(fd_uart4, jpeg_start, valid_len, TX_OUT_TIMEOUT_MS);
          uart_write_all(fd_uart4, k_extra_eoi4, 8u, TX_OUT_TIMEOUT_MS);
          uart_write_all(fd_usart6, jpeg_start, valid_len, TX_OUT_TIMEOUT_MS);
          uart_write_all(fd_usart6, k_extra_eoi4, 8u, TX_OUT_TIMEOUT_MS);
          UART2_Debug_Print("UART4 & UART6 Transfer Complete.\r\n");
          return;
        }
      else
        {
          snprintf(debug_msg, sizeof(debug_msg),
                   "[%s] Error: RingBuffer RX Timeout (%lu / %lu bytes).\r\n",
                   cam_name, (unsigned long)rx_count, (unsigned long)payload_size);
          UART2_Debug_Print(debug_msg);
          if (rx_count == 0u && xfer_try < 2)
            {
              UART2_Debug_Print("[CAM] 0 bytes after READY -> retrying SNAP once...\r\n");
              continue;
            }
          return;
        }
    }
}

/* ================================================================== */
/*  Application Entry Point                                           */
/* ================================================================== */

int main(int argc, FAR char *argv[])
{
  char devpath[16];
  char path_rgb[16]    = "none";
  char path_nir[16]    = "none";
  char path_uart4[16]  = "none";
  char path_usart6[16] = "none";
  int  fd_rgb    = -1;
  int  fd_nir    = -1;
  int  fd_uart4  = -1;
  int  fd_usart6 = -1;

  (void)argc;
  (void)argv;

  /* Set PB4 HIGH (ENABLE_Pin) to power on the H7 OpenMVs */
  stm32_configgpio(GPIO_ENABLE_PIN);
  stm32_gpiowrite(GPIO_ENABLE_PIN, true);

  /* Keep SPI CS pins HIGH (Idle State) */
  stm32_configgpio(GPIO_SPI3_CS_PIN);
  stm32_gpiowrite(GPIO_SPI3_CS_PIN, true);
  stm32_configgpio(GPIO_SPI4_CS_PIN);
  stm32_gpiowrite(GPIO_SPI4_CS_PIN, true);

  /* Open USART2 debug terminal unless USART2 is already /dev/console */
#ifndef CONFIG_USART2_SERIAL_CONSOLE
  if (get_stm32_uart_devpath(2, devpath, sizeof(devpath)) == 0)
    {
      g_fd_usart2 = uart_open_and_configure(devpath);
    }
#endif

  /* Open USART3 (RGB), UART7 (NIR), UART4 (Out1/CMD), USART6 (Out2/CMD) */
  if (get_stm32_uart_devpath(3, devpath, sizeof(devpath)) == 0)
    {
      snprintf(path_rgb, sizeof(path_rgb), "%s", devpath);
      fd_rgb = uart_open_and_configure(devpath);
    }
  if (get_stm32_uart_devpath(7, devpath, sizeof(devpath)) == 0)
    {
      snprintf(path_nir, sizeof(path_nir), "%s", devpath);
      fd_nir = uart_open_and_configure(devpath);
    }
  if (get_stm32_uart_devpath(4, devpath, sizeof(devpath)) == 0)
    {
      snprintf(path_uart4, sizeof(path_uart4), "%s", devpath);
      fd_uart4 = uart_open_and_configure(devpath);
    }
  if (get_stm32_uart_devpath(6, devpath, sizeof(devpath)) == 0)
    {
      snprintf(path_usart6, sizeof(path_usart6), "%s", devpath);
      fd_usart6 = uart_open_and_configure(devpath);
    }

  if (fd_uart4 < 0 && fd_usart6 < 0)
    {
      UART2_Debug_Print("[CAM_BOARD] FATAL: Neither UART4 nor USART6 could be opened!\r\n");
      goto cleanup;
    }

  uart_flush_rx(fd_uart4);
  uart_flush_rx(fd_usart6);

  {
    char boot_msg[160];
    snprintf(boot_msg, sizeof(boot_msg),
             "\r\n[CAM_BOARD] UARTs: RGB(%s)=%d NIR(%s)=%d UART4(%s)=%d USART6(%s)=%d\r\n",
             path_rgb, fd_rgb, path_nir, fd_nir,
             path_uart4, fd_uart4, path_usart6, fd_usart6);
    UART2_Debug_Print(boot_msg);
  }

  UART2_Debug_Print("[CAM_BOARD] Boot OK. Always waiting for command (0xCA / CAM / SNAP)...\r\n");

  char    ascii_cmd[8];
  uint8_t ascii_idx = 0;
  memset(ascii_cmd, 0, sizeof(ascii_cmd));

  /* Infinite command wait loop — exact match to CAM_Board_Test */
  while (1)
    {
      struct pollfd pfds[2];
      nfds_t nfds = 0;

      if (fd_uart4 >= 0)
        {
          pfds[nfds].fd      = fd_uart4;
          pfds[nfds].events  = POLLIN;
          pfds[nfds].revents = 0;
          nfds++;
        }
      if (fd_usart6 >= 0)
        {
          pfds[nfds].fd      = fd_usart6;
          pfds[nfds].events  = POLLIN;
          pfds[nfds].revents = 0;
          nfds++;
        }

      int pret = poll(pfds, nfds, 100);
      if (pret <= 0)
        {
          continue;
        }

      uint8_t trigger_capture = 0;
      uint8_t cmd_byte = 0;

      for (nfds_t i = 0; i < nfds && !trigger_capture; i++)
        {
          if (!(pfds[i].revents & POLLIN))
            {
              continue;
            }

          while (read(pfds[i].fd, &cmd_byte, 1) == 1)
            {
              if (cmd_byte == CAM_CMD_BYTE)
                {
                  trigger_capture = 1;
                  ascii_idx = 0;
                  memset(ascii_cmd, 0, sizeof(ascii_cmd));
                  break;
                }

              if (ascii_idx < sizeof(ascii_cmd) - 1u)
                {
                  ascii_cmd[ascii_idx++] = (char)cmd_byte;
                  ascii_cmd[ascii_idx]   = '\0';
                }
              else
                {
                  memmove(ascii_cmd, ascii_cmd + 1, sizeof(ascii_cmd) - 2u);
                  ascii_cmd[sizeof(ascii_cmd) - 2u] = (char)cmd_byte;
                  ascii_cmd[sizeof(ascii_cmd) - 1u] = '\0';
                }

              if (strstr(ascii_cmd, "CAM") != NULL ||
                  strstr(ascii_cmd, "SNAP") != NULL)
                {
                  trigger_capture = 1;
                  ascii_idx = 0;
                  memset(ascii_cmd, 0, sizeof(ascii_cmd));
                  break;
                }
            }
        }

      if (trigger_capture)
        {
          packet_counter++;
          UART2_Debug_Print("\r\n[CAM_BOARD] Command received! Capturing RGB + NIR...\r\n");

          /* Notify ADCS that command was received (filtered as non-JPEG before FFD8) */
          uart_write_all(fd_uart4, (const uint8_t *)"CAM_OK\n", 7u, 100u);
          uart_write_all(fd_usart6, (const uint8_t *)"CAM_OK\n", 7u, 100u);

          /* 1. Fetch image from RGB Camera via USART3 and forward to UART4 & USART6 */
          Fetch_Camera_Image("RGB", fd_rgb, fd_uart4, fd_usart6);

          /* 2. Short gap before NIR image */
          usleep(INTER_CAM_DELAY_US);

          /* 3. Fetch image from NIR Camera via UART7 and forward to UART4 & USART6 */
          Fetch_Camera_Image("NIR", fd_nir, fd_uart4, fd_usart6);

          /* Flush any duplicate command bytes queued during capture */
          uart_flush_rx(fd_uart4);
          uart_flush_rx(fd_usart6);
          ascii_idx = 0;
          memset(ascii_cmd, 0, sizeof(ascii_cmd));

          UART2_Debug_Print(
            "\r\n[CAM_BOARD] Capture & transmit complete. Returning to command waiting mode...\r\n");
        }
    }

cleanup:
  if (fd_rgb >= 0) close(fd_rgb);
  if (fd_nir >= 0) close(fd_nir);
  if (fd_uart4 >= 0) close(fd_uart4);
  if (fd_usart6 >= 0) close(fd_usart6);
  if (g_fd_usart2 >= 0) close(g_fd_usart2);
  return -1;
}
