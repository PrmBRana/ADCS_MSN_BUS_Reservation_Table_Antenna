/****************************************************************************
 * apps/examples/EPDM/mag_test.c
 *
 * Bring-up & streaming driver: 4x RM3100 on shared SPI3 (EPDM quad-mag BBM)
 * Target: STM32F427VIT6 (NuttX stm32f427-custom)
 * Ported directly from bare-metal EPDM_Quad_MAG_BBM_Test.
 *
 * Pin map (exact match to bare-metal):
 *   SPI3 : PC10 SCK, PC11 MISO, PC12 MOSI  (mode 0, <= 1 MHz per RM3100 manual)
 *   CS   : PB0 / PB1 / PB2 / PB10          (sensors 1..4, active low)
 *   EN   : PD11 / PD10 / PD9 / PD8         (NPN -> LTC4361-2 ~ON, HIGH = enabled)
 *   DRDY : PD7 / PD6 / PD5 / PD4           (sensors 1..4, active high)
 *   UART4: PA0 TX, PA1 RX                  (MSN_BUS command + binary stream)
 *   UART7: PE7 RX, PE8 TX                  (FTDI debug diagnostics, 115200 8N1)
 ****************************************************************************/

#include <nuttx/config.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>

#include <arch/board/board.h>
#include <nuttx/spi/spi.h>

#include "mag_test.h"

/* Kernel-exported STM32 flat-build GPIO & SPI APIs */

extern int  stm32_configgpio(uint32_t cfgset);
extern void stm32_gpiowrite(uint32_t pinset, bool value);
extern bool stm32_gpioread(uint32_t pinset);
extern struct spi_dev_s *stm32_spibus_initialize(int bus);

/* STM32F4 20-bit GPIO pinset encoding (mirrors arch/arm/src/stm32/stm32_gpio.h) */

#define EPDM_GPIO_INPUT         (0u << 18)
#define EPDM_GPIO_OUTPUT        (1u << 18)
#define EPDM_GPIO_FLOAT         (0u << 16)
#define EPDM_GPIO_SPEED_2MHz    (0u << 10)
#define EPDM_GPIO_SPEED_50MHz   (2u << 10)
#define EPDM_GPIO_PUSHPULL      (0u)
#define EPDM_GPIO_OUTPUT_SET    (1u << 8)
#define EPDM_GPIO_OUTPUT_CLEAR  (0u)

#define EPDM_GPIO_PORTB         (1u << 4)
#define EPDM_GPIO_PORTD         (3u << 4)

#define EPDM_PIN_CS(port, pin)  (EPDM_GPIO_OUTPUT | EPDM_GPIO_PUSHPULL | \
                                 EPDM_GPIO_SPEED_50MHz | EPDM_GPIO_OUTPUT_SET | \
                                 (port) | (pin))
#define EPDM_PIN_EN(port, pin)  (EPDM_GPIO_OUTPUT | EPDM_GPIO_PUSHPULL | \
                                 EPDM_GPIO_SPEED_2MHz | EPDM_GPIO_OUTPUT_CLEAR | \
                                 (port) | (pin))
#define EPDM_PIN_DRDY(port, pin) (EPDM_GPIO_INPUT | EPDM_GPIO_FLOAT | \
                                  (port) | (pin))

/* Cortex-M4 DWT cycle counter registers for microsecond timing */

#define COREDEBUG_DEMCR         (*(volatile uint32_t *)0xE000EDFCu)
#define COREDEBUG_DEMCR_TRCENA  (1u << 24)
#define DWT_CTRL                (*(volatile uint32_t *)0xE0001000u)
#define DWT_CTRL_CYCCNTENA      (1u << 0)
#define DWT_CYCCNT              (*(volatile uint32_t *)0xE0001004u)

/* ------------------------- Test options ------------------------- */

#define MAG_TEST_RUN_BIST        1    /* RM3100 built-in self test (checks coil oscillators) */
#define MAG_TEST_RAIL_ISOLATION  0    /* one rail at a time; see warning at test_isolation() */

/* ------------------------- Power / OCP -------------------------- */

#define EN_OFF           false        /* STM32 LOW -> NPN OFF -> LTC4361 ~ON HIGH */
#define EN_ON            true         /* STM32 HIGH -> NPN ON -> LTC4361 ~ON LOW  */
#define RAIL_OFF_MS      200u         /* clear latched-off LTC4361-2 and drain 10 uF */
#define RAIL_SETTLE_MS   300u         /* turn-on delay + gate ramp + sensor start */

/* ------------------------- RM3100 ------------------------------- */

#define REG_POLL         0x00u
#define REG_CMM          0x01u
#define REG_CCX          0x04u
#define REG_TMRC         0x0Bu
#define REG_MX           0x24u
#define REG_BIST         0x33u
#define REG_STATUS       0x34u
#define REG_HSHAKE       0x35u
#define REG_REVID        0x36u
#define READ_BIT         0x80u
#define POLL_XYZ         0x70u
#define REVID_EXPECTED   0x22u        /* value seen on RM3100 parts */

#define GAIN_LSB_PER_UT  75           /* typ. @ 200 cycle counts, 3.0 V, 121 ohm */
#define DRDY_TIMEOUT_MS  50u
#define NUM_MAG          4
#define RM3100_SPI_BUS   3
#define RM3100_SPI_FREQ  700000u      /* <= 1 MHz per RM3100 manual (42MHz/64 = 656.25 kHz) */

typedef struct
{
  uint32_t    cs_gpio;
  uint32_t    en_gpio;
  uint32_t    drdy_gpio;
  const char *drdy_name;
  bool        alive;
} mag_t;

static mag_t mag[NUM_MAG] =
{
  { EPDM_PIN_CS(EPDM_GPIO_PORTB, 0u),  EPDM_PIN_EN(EPDM_GPIO_PORTD, 11u), EPDM_PIN_DRDY(EPDM_GPIO_PORTD, 7u), "PD7", false },
  { EPDM_PIN_CS(EPDM_GPIO_PORTB, 1u),  EPDM_PIN_EN(EPDM_GPIO_PORTD, 10u), EPDM_PIN_DRDY(EPDM_GPIO_PORTD, 6u), "PD6", false },
  { EPDM_PIN_CS(EPDM_GPIO_PORTB, 2u),  EPDM_PIN_EN(EPDM_GPIO_PORTD, 9u),  EPDM_PIN_DRDY(EPDM_GPIO_PORTD, 5u), "PD5", false },
  { EPDM_PIN_CS(EPDM_GPIO_PORTB, 10u), EPDM_PIN_EN(EPDM_GPIO_PORTD, 8u),  EPDM_PIN_DRDY(EPDM_GPIO_PORTD, 4u), "PD4", false },
};

typedef enum
{
  MEAS_OK = 0,
  MEAS_DRDY_PIN_FAIL,
  MEAS_TIMEOUT,
  MEAS_SPI_ERR
} meas_res_t;

typedef struct
{
  uint32_t t_us;        /* POLL done -> DRDY seen */
  bool     pin_cleared; /* DRDY pin low again after reading results */
} meas_info_t;

static struct spi_dev_s *g_spi3    = NULL;
static int               g_fd_uart4 = -1;
static int               g_fd_uart7 = -1;

/* ------------------------- Helpers ------------------------------ */

uint32_t epdm_get_tick_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL +
                    (uint64_t)ts.tv_nsec / 1000000ULL);
}

int epdm_uart_write_all(int fd, const uint8_t *buf, uint16_t len,
                        uint32_t timeout_ms)
{
  uint16_t sent = 0;
  uint32_t start = epdm_get_tick_ms();

  if (fd < 0 || buf == NULL || len == 0)
    {
      return -1;
    }

  while (sent < len)
    {
      ssize_t n = write(fd, &buf[sent], len - sent);
      if (n > 0)
        {
          sent += (uint16_t)n;
        }
      else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        {
          if ((uint32_t)(epdm_get_tick_ms() - start) >= timeout_ms)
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

static void dbg(const char *fmt, ...)
{
  char buf[200];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);

  if (n > 0)
    {
      if (n >= (int)sizeof(buf))
        {
          n = (int)sizeof(buf) - 1;
        }

      if (g_fd_uart7 >= 0)
        {
          epdm_uart_write_all(g_fd_uart7, (const uint8_t *)buf,
                              (uint16_t)n, 100u);
        }
      else
        {
          fwrite(buf, 1, (size_t)n, stdout);
          fflush(stdout);
        }
    }
}

static void dwt_init(void)
{
  COREDEBUG_DEMCR |= COREDEBUG_DEMCR_TRCENA;
  DWT_CYCCNT = 0;
  DWT_CTRL |= DWT_CTRL_CYCCNTENA;
}

static void fmt_x100(char *out, size_t n, int32_t v)   /* v = value * 100 */
{
  int32_t a = (v < 0) ? -v : v;
  snprintf(out, n, "%s%ld.%02ld",
           (v < 0) ? "-" : "", (long)(a / 100), (long)(a % 100));
}

static inline void cs_low(const mag_t *m)
{
  stm32_gpiowrite(m->cs_gpio, false);
}

static inline void cs_high(const mag_t *m)
{
  stm32_gpiowrite(m->cs_gpio, true);
}

static inline bool drdy_pin(const mag_t *m)
{
  return stm32_gpioread(m->drdy_gpio);
}

/* SPI3 full-duplex transfer with per-sensor manual CS (PB0/PB1/PB2/PB10) */

static int mag_xfer(const mag_t *m, const uint8_t *tx, uint8_t *rx, uint16_t n)
{
  if (g_spi3 == NULL)
    {
      return -1;
    }

  SPI_LOCK(g_spi3, true);
  SPI_SETMODE(g_spi3, SPIDEV_MODE0);
  SPI_SETBITS(g_spi3, 8);
  SPI_SETFREQUENCY(g_spi3, RM3100_SPI_FREQ);

  cs_low(m);
  SPI_EXCHANGE(g_spi3, tx, rx, n);
  cs_high(m);

  SPI_LOCK(g_spi3, false);
  return 0;
}

/* Read: first returned byte is STATUS (DRDY in bit 7), data follows. */

static int mag_read(const mag_t *m, uint8_t reg, uint8_t *buf, uint8_t len,
                    uint8_t *status)
{
  uint8_t tx[16];
  uint8_t rx[16];

  if (len == 0 || len > 15)
    {
      return -1;
    }

  memset(tx, 0, sizeof(tx));
  memset(rx, 0, sizeof(rx));
  tx[0] = (uint8_t)(reg | READ_BIT);

  int st = mag_xfer(m, tx, rx, (uint16_t)(len + 1u));
  if (st == 0)
    {
      if (status != NULL)
        {
          *status = rx[0];
        }
      memcpy(buf, &rx[1], len);
    }

  return st;
}

static int mag_write(const mag_t *m, uint8_t reg, const uint8_t *data,
                     uint8_t len)
{
  uint8_t tx[9];
  uint8_t rx[9];

  if (len == 0 || len > 8)
    {
      return -1;
    }

  tx[0] = (uint8_t)(reg & 0x7Fu);
  memcpy(&tx[1], data, len);
  return mag_xfer(m, tx, rx, (uint16_t)(len + 1u));
}

static int mag_write1(const mag_t *m, uint8_t reg, uint8_t val)
{
  return mag_write(m, reg, &val, 1u);
}

/* ------------------------- Rails -------------------------------- */

static void rail_set(int i, bool on)
{
  stm32_gpiowrite(mag[i].en_gpio, on ? EN_ON : EN_OFF);
}

static void rails_all(bool on)
{
  for (int i = 0; i < NUM_MAG; i++)
    {
      rail_set(i, on);
    }
}

#if MAG_TEST_RAIL_ISOLATION
static void rails_cycle(void)
{
  rails_all(false);
  usleep(RAIL_OFF_MS * 1000u);
  rails_all(true);
  usleep(RAIL_SETTLE_MS * 1000u);
}
#endif

/* ------------------------- Measurement -------------------------- */

static int32_t to_i32(const uint8_t *b)
{
  int32_t v = ((int32_t)b[0] << 16) | ((int32_t)b[1] << 8) | b[2];
  if (v & 0x800000)
    {
      v |= (int32_t)0xFF000000; /* sign-extend 24-bit two's complement */
    }
  return v;
}

static meas_res_t mag_measure(const mag_t *m, int32_t c[3], meas_info_t *mi)
{
  uint8_t poll_cmd[2] = { REG_POLL, POLL_XYZ };
  uint8_t rx2[2] = { 0, 0 };

  if (mag_xfer(m, poll_cmd, rx2, 2u) != 0)
    {
      return MEAS_SPI_ERR;
    }

  uint32_t t0 = DWT_CYCCNT;
  uint32_t t0_ms = epdm_get_tick_ms();
  uint32_t timeout_cyc = (STM32_SYSCLK_FREQUENCY / 1000u) * DRDY_TIMEOUT_MS;
  bool pin = false;

  while ((uint32_t)(DWT_CYCCNT - t0) < timeout_cyc &&
         (uint32_t)(epdm_get_tick_ms() - t0_ms) < (DRDY_TIMEOUT_MS + 5u))
    {
      if (drdy_pin(m))
        {
          pin = true;
          break;
        }
    }

  mi->t_us = (uint32_t)(DWT_CYCCNT - t0) / (STM32_SYSCLK_FREQUENCY / 1000000u);

  if (!pin)
    {
      /* Cross-check with STATUS register to separate "DRDY wiring" from "no data" */
      uint8_t st = 0;
      if (mag_read(m, REG_STATUS, &st, 1u, NULL) != 0)
        {
          return MEAS_SPI_ERR;
        }
      if (!(st & 0x80u))
        {
          return MEAS_TIMEOUT;
        }
    }

  uint8_t raw[9];
  if (mag_read(m, REG_MX, raw, 9u, NULL) != 0)
    {
      return MEAS_SPI_ERR;
    }

  c[0] = to_i32(&raw[0]);
  c[1] = to_i32(&raw[3]);
  c[2] = to_i32(&raw[6]);

  mi->pin_cleared = !drdy_pin(m); /* DRDY clears on first results read */
  return pin ? MEAS_OK : MEAS_DRDY_PIN_FAIL;
}

/* ------------------------- Per-sensor tests --------------------- */

static bool test_cc_rw(const mag_t *m)
{
  const uint8_t t[6] = { 0x00, 0x64, 0x00, 0x64, 0x00, 0x64 };
  const uint8_t d[6] = { 0x00, 0xC8, 0x00, 0xC8, 0x00, 0xC8 };
  uint8_t rb[6] = { 0 };

  if (mag_write(m, REG_CCX, t, 6u) != 0)
    {
      return false;
    }
  if (mag_read(m, REG_CCX, rb, 6u, NULL) != 0)
    {
      return false;
    }

  bool ok = (memcmp(rb, t, 6u) == 0);
  mag_write(m, REG_CCX, d, 6u);
  return ok;
}

#if MAG_TEST_RUN_BIST
static bool test_bist(const mag_t *m, uint8_t *bist, bool *drdy_seen)
{
  uint8_t rd = 0;
  *drdy_seen = false;

  if (mag_write1(m, REG_BIST, 0x8Fu) != 0)   /* STE=1, BW=11, BP=11 */
    {
      return false;
    }
  if (mag_write1(m, REG_POLL, POLL_XYZ) != 0)
    {
      return false;
    }

  uint32_t t0 = epdm_get_tick_ms();
  while ((uint32_t)(epdm_get_tick_ms() - t0) < 100u)
    {
      if (drdy_pin(m))
        {
          *drdy_seen = true;
          break;
        }
      usleep(200);
    }

  if (mag_read(m, REG_BIST, &rd, 1u, NULL) != 0)
    {
      return false;
    }

  *bist = rd;
  mag_write1(m, REG_BIST, 0x00u); /* leave self-test mode */
  return true;
}
#endif

static void probe(int i)
{
  mag_t *m = &mag[i];
  uint8_t st = 0;
  uint8_t id = 0;

  bool spi_ok = (mag_read(m, REG_REVID, &id, 1u, &st) == 0);
  m->alive = spi_ok && id != 0x00u && id != 0xFFu;
  dbg("S%d: REVID=0x%02X status=0x%02X DRDY(%s)=%d -> %s%s\r\n",
      i + 1, id, st, m->drdy_name, drdy_pin(m) ? 1 : 0,
      m->alive ? "ALIVE" : "NO RESPONSE",
      (m->alive && id != REVID_EXPECTED) ? " (REVID != 0x22, note it)" : "");

  if (!m->alive)
    {
      return;
    }

  /* Power-on defaults from Table 5-1. Read these before anything else touches the part. */
  uint8_t hs = 0;
  uint8_t tmrc = 0;
  uint8_t cc[6] = { 0 };
  static const uint8_t cc_def[6] = { 0x00, 0xC8, 0x00, 0xC8, 0x00, 0xC8 };

  mag_read(m, REG_HSHAKE, &hs, 1u, NULL);
  mag_read(m, REG_TMRC, &tmrc, 1u, NULL);
  mag_read(m, REG_CCX, cc, 6u, NULL);

  bool defs = (hs == 0x1Bu) && (tmrc == 0x96u) &&
              (memcmp(cc, cc_def, 6u) == 0);
  dbg("    defaults: HSHAKE=0x%02X (1B) TMRC=0x%02X (96) "
      "CC=%02X%02X/%02X%02X/%02X%02X (00C8 x3) -> %s\r\n",
      hs, tmrc, cc[0], cc[1], cc[2], cc[3], cc[4], cc[5],
      defs ? "PASS" : "FAIL");

  dbg("    cycle-count write/readback (MOSI data path) -> %s\r\n",
      test_cc_rw(m) ? "PASS" : "FAIL");

#if MAG_TEST_RUN_BIST
  uint8_t b = 0;
  bool seen = false;
  if (test_bist(m, &b, &seen))
    {
      bool xok = (b & 0x10u) != 0;
      bool yok = (b & 0x20u) != 0;
      bool zok = (b & 0x40u) != 0;
      bool ste = (b & 0x80u) != 0;
      dbg("    BIST=0x%02X STE=%d X=%d Y=%d Z=%d DRDY pin=%s -> %s\r\n",
          b, ste ? 1 : 0, xok ? 1 : 0, yok ? 1 : 0, zok ? 1 : 0,
          seen ? "seen" : "NOT seen",
          (ste && xok && yok && zok) ? "PASS"
                                     : "FAIL (check coil/bias connections)");
    }
  else
    {
      dbg("    BIST: SPI error\r\n");
    }
#endif
}

#if MAG_TEST_RAIL_ISOLATION
static void test_isolation(void)
{
  dbg("\r\n-- Rail isolation (measure the OFF rails during each pause) --\r\n");
  for (int p = 0; p < NUM_MAG; p++)
    {
      rails_all(false);
      usleep(RAIL_OFF_MS * 1000u);
      rail_set(p, true);
      usleep(RAIL_SETTLE_MS * 1000u);
      dbg("EN%d only: REVID =", p + 1);
      for (int q = 0; q < NUM_MAG; q++)
        {
          uint8_t id = 0;
          mag_read(&mag[q], REG_REVID, &id, 1u, NULL);
          dbg(" S%d:0x%02X", q + 1, id);
        }
      dbg("\r\n    measure 3V3_x rails now (5 s)...\r\n");
      sleep(5);
    }
  rails_cycle();
}
#endif

int MagTest_Init(int fd_uart4, int fd_uart7)
{
  g_fd_uart4 = fd_uart4;
  g_fd_uart7 = fd_uart7;

  dwt_init();

  /* Configure all CS (initial HIGH), EN (initial LOW), DRDY (INPUT FLOAT) */
  for (int i = 0; i < NUM_MAG; i++)
    {
      stm32_configgpio(mag[i].cs_gpio);
      stm32_configgpio(mag[i].en_gpio);
      stm32_configgpio(mag[i].drdy_gpio);
      cs_high(&mag[i]);
      rail_set(i, false);
    }

  g_spi3 = stm32_spibus_initialize(RM3100_SPI_BUS);
  if (g_spi3 == NULL)
    {
      dbg("[EPDM] ERROR: Failed to initialize SPI3!\r\n");
      return -1;
    }

  usleep(100000u);
  dbg("\r\n\r\n=== EPDM quad RM3100 bring-up (SPI3) ===\r\n");

  /* Configure SPI3 mode 0, 8-bit, <= 1 MHz and log actual frequency */
  SPI_LOCK(g_spi3, true);
  SPI_SETMODE(g_spi3, SPIDEV_MODE0);
  SPI_SETBITS(g_spi3, 8);
  uint32_t actual_hz = SPI_SETFREQUENCY(g_spi3, RM3100_SPI_FREQ);
  SPI_LOCK(g_spi3, false);

  uint32_t div = (actual_hz > 0u) ? (STM32_PCLK1_FREQUENCY / actual_hz) : 0u;
  dbg("SPI3: PCLK1=%lu Hz, /%lu -> %lu Hz %s\r\n",
      (unsigned long)STM32_PCLK1_FREQUENCY,
      (unsigned long)div,
      (unsigned long)actual_hz,
      (actual_hz <= 1000000u)
          ? "(OK, <= 1 MHz)"
          : "(WARNING: above the 1 MHz limit in the manual)");
  dbg("SPI3 mode: CPOL=0 CPHA=0 (OK)\r\n");

  /* Power all four rails together before any bus traffic (avoids back-powering) */
  dbg("Enabling all four rails (EN high -> LTC4361 ~ON low), waiting %u ms...\r\n",
      (unsigned)RAIL_SETTLE_MS);
  rails_all(true);
  usleep(RAIL_SETTLE_MS * 1000u);

  for (int i = 0; i < NUM_MAG; i++)
    {
      probe(i);
    }

  int alive = 0;
  for (int i = 0; i < NUM_MAG; i++)
    {
      alive += mag[i].alive ? 1 : 0;
    }
  dbg("Result: %d of %d sensors responding\r\n", alive, NUM_MAG);

#if MAG_TEST_RAIL_ISOLATION
  test_isolation();
  for (int i = 0; i < NUM_MAG; i++)
    {
      probe(i);
    }
#endif

  dbg("--- streaming ---\r\n");
  return 0;
}

static void pack_i32_be(uint8_t *dst, int32_t val)
{
  uint32_t u = (uint32_t)val;
  dst[0] = (uint8_t)((u >> 24) & 0xFFu);
  dst[1] = (uint8_t)((u >> 16) & 0xFFu);
  dst[2] = (uint8_t)((u >> 8)  & 0xFFu);
  dst[3] = (uint8_t)(u & 0xFFu);
}

void MagTest_SampleAndSend(void)
{
  /* Continuous 48-byte sample (4 sensors x 3 axes x int32 BE x100 uT).
   * Single "EPDM" header is sent once at START.
   */
  uint8_t epdm_pkt[NUM_MAG * 3 * 4];
  uint16_t idx = 0u;

  for (int i = 0; i < NUM_MAG; i++)
    {
      int32_t x100 = 0;
      int32_t y100 = 0;
      int32_t z100 = 0;

      if (mag[i].alive)
        {
          int32_t c[3] = { 0, 0, 0 };
          meas_info_t mi = { 0, false };
          meas_res_t r = mag_measure(&mag[i], c, &mi);

          if (r == MEAS_OK || r == MEAS_DRDY_PIN_FAIL)
            {
              float fx = ((float)c[0] / GAIN_LSB_PER_UT) * 100.0f;
              float fy = ((float)c[1] / GAIN_LSB_PER_UT) * 100.0f;
              float fz = ((float)c[2] / GAIN_LSB_PER_UT) * 100.0f;
              x100 = (int32_t)((fx >= 0.0f) ? (fx + 0.5f) : (fx - 0.5f));
              y100 = (int32_t)((fy >= 0.0f) ? (fy + 0.5f) : (fy - 0.5f));
              z100 = (int32_t)((fz >= 0.0f) ? (fz + 0.5f) : (fz - 0.5f));

              char x[16], y[16], z[16], b[16];
              fmt_x100(x, sizeof(x), x100);
              fmt_x100(y, sizeof(y), y100);
              fmt_x100(z, sizeof(z), z100);
              float mg = sqrtf((float)c[0] * c[0] +
                               (float)c[1] * c[1] +
                               (float)c[2] * c[2]);
              fmt_x100(b, sizeof(b), (int32_t)(mg * 100.0f / GAIN_LSB_PER_UT));
              dbg("S%d %8ld %8ld %8ld cnt | %7s %7s %7s uT | |B|=%s uT | %lu us%s%s\r\n",
                  i + 1, (long)c[0], (long)c[1], (long)c[2], x, y, z, b,
                  (unsigned long)mi.t_us,
                  (r == MEAS_DRDY_PIN_FAIL)
                      ? " | DRDY pin never rose (STATUS ok): check wiring"
                      : "",
                  mi.pin_cleared ? "" : " | DRDY pin not cleared after read");
            }
          else if (r == MEAS_TIMEOUT)
            {
              dbg("S%d: no DRDY (pin or STATUS) within %u ms\r\n",
                  i + 1, (unsigned)DRDY_TIMEOUT_MS);
            }
          else
            {
              dbg("S%d: SPI error\r\n", i + 1);
            }
        }

      pack_i32_be(&epdm_pkt[idx], x100); idx += 4u;
      pack_i32_be(&epdm_pkt[idx], y100); idx += 4u;
      pack_i32_be(&epdm_pkt[idx], z100); idx += 4u;
    }

  epdm_uart_write_all(g_fd_uart4, epdm_pkt, idx, 100u);
  dbg("\r\n");
}

void MagTest_Loop(void)
{
  MagTest_SampleAndSend();
  usleep(MAG_LOOP_PERIOD_MS * 1000u);
}
