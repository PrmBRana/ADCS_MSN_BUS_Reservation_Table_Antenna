# Complete Build & Flashing Guide — OBC (M4 / M0+), Ground Station, ADCS, EPDM & Camera

This guide covers building, flashing, serial console verification, and troubleshooting for **all 6 firmware targets** plus the **Ground Station (GS) GUI**.

---

## 1. Quick Reference Table (All 6 Firmware Targets)

| # | Board / Core | MCU | NuttX Config / Directory | Output Binary | Flash Address | Build Command | Flash Command |
|:-:|:---|:---|:---|:---|:---|:---|:---|
| 1 | **OBC CPU1 (M4 — NuttX)** | STM32WL55JC1 | `nucleo-wl55jc:nsh` | `nuttx/nuttx.bin` | `0x08000000` (Sectors 0–74) | `make build_m4` | `make flash_M4` |
| 2 | **Satellite CPU2 (M0+ — Radio)** | STM32WL55JC1 | `Satellite_M0+/Com_sat` | `Satellite_M0+/Com_sat/satellite.bin` | `0x08032000` (Sectors 100–127) | `make build_sat_m0` | `make flash_M0` |
| 3 | **Ground Station CPU2 (M0+ — Radio)** | STM32WL55JC2 | `Ground_Station` | `Ground_Station/gs_m0plus.bin` | `0x08032000` (Sectors 100–127) | `make build_gs` | `make flash_GS` |
| 4 | **ADCS / Mission Bus (`MSN_BUS`)** | STM32F427VIT6 | `stm32f427-custom:msn_bus` | `nuttx/nuttx.bin` | `0x08000000` | `cd nuttx && make distclean && ./tools/configure.sh -l stm32f427-custom:msn_bus && make -j$(nproc)` | `st-flash` / `openocd` / `STM32_Programmer_CLI` (see §7) |
| 5 | **EPDM Payload** | STM32F427VIT6 | `stm32f427-custom:epdm` | `nuttx/nuttx.bin` | `0x08000000` | `cd nuttx && make distclean && ./tools/configure.sh -l stm32f427-custom:epdm && make -j$(nproc)` | `st-flash` / `openocd` / `STM32_Programmer_CLI` (see §8) |
| 6 | **Camera Controller (`camera_MSN2`)** | STM32F427VIT6 | `stm32f427-custom:camera_msn2` | `nuttx/nuttx.bin` | `0x08000000` | `cd nuttx && make distclean && ./tools/configure.sh -l stm32f427-custom:camera_msn2 && make -j$(nproc)` | `st-flash` / `openocd` / `STM32_Programmer_CLI` (see §9) |

> [!WARNING]
> **Critical Rule:** `make flash_M4` is ONLY for the **STM32WL55JC OBC**. Never run `make flash_M4` while connected to an STM32F427 board (`MSN_BUS`, `EPDM`, `camera_MSN2`). And after building/flashing STM32F427 boards, always restore the STM32WL55 OBC config (`make -C nuttx distclean && make configure_m4`) before building `M4` again.

---

## 2. Prerequisites & Repository Setup

### Install Required Tools (Ubuntu / Debian)
```bash
sudo apt update
sudo apt install -y gcc-arm-none-eabi binutils-arm-none-eabi make openocd stlink-tools kconfig-frontends python3 python3-pip python3-tk git
```
*(Optional)* Install STMicroelectronics **STM32CubeProgrammer** (`STM32_Programmer_CLI`) if you prefer ST's CLI tool (`make flash_GS` uses it when available and falls back to OpenOCD automatically).

### Clone or Pull Latest Code
```bash
git clone https://github.com/PrmBRana/EPDM_ADCS_MANBUS_Mission-Code.git
cd EPDM_ADCS_MANBUS_Mission-Code
```
If already cloned:
```bash
cd EPDM_ADCS_MANBUS_Mission-Code
git pull origin main
```

---

## 3. STM32WL55JC Dual-Core Flash Map & Watchdog Safety

The STM32WL55JC has **256 KB internal flash** (128 sectors × 2 KB):

| Flash Address | Sectors | Size | Owner / Purpose |
|:---|:---|:---|:---|
| `0x08000000 – 0x080317FF` | `0 – 98` | 198 KB | **CPU1 (Cortex-M4):** Apache NuttX RTOS (`nuttx/nuttx.bin`) |
| `0x08031800 – 0x08031FFF` | `99` | 2 KB | **Internal Flags:** Lifetime days, boot count, antenna deploy flag (preserved by `flash_M4`, which only erases sectors `0–74`) |
| `0x08032000 – 0x0803FFFF` | `100 – 127` | 56 KB | **CPU2 (Cortex-M0+):** Standalone Radio Coprocessor (`satellite.bin` or `gs_m0plus.bin`) |

### Watchdog-Safe Flashing (`flash_wdt_safe.sh`)
The satellite OBC board has an **external 1.6 s hardware watchdog** on **`PB8`**. Standard flashing tools stall and trigger a reset mid-flash.
Both `make flash_M4` and `make flash_M0` automatically run [`flash_wdt_safe.sh`](flash_wdt_safe.sh), which:
1. Keeps `PA8` (`EN_UNREG`) and `PA15` (`BURNER_SIGNAL`) safely **LOW** with pull-downs while halted.
2. Toggles `PB8` between every 8-sector erase batch and every 16 KB write/verify chunk so the external watchdog never resets the board.
3. Clears `FLASH_ACR.EMPTY` (`bit 16` of `0x58004000`) so CPU1 boots straight from Flash instead of the ST ROM bootloader.

> [!CAUTION]
> **DO NOT run Mass Erase (`-e all`)** on STM32WL55 unless you intend to wipe **both** M4 and M0+ and Sector 99 flags. If you ever do a full chip erase, re-flash both cores and **unplug/replug power** once afterward to clear `FLASH_ACR.EMPTY`.

---

## 4. Part A — Flashing Satellite OBC Cortex-M4 (NuttX)

Run from the repository root:

```bash
# 1. (Only needed if nuttx/.config was previously changed to an F427 board)
make -C nuttx distclean
make configure_m4

# 2. Build nuttx/nuttx.bin (CPU1)
make build_m4

# 3. Connect ST-LINK to Satellite STM32WL55JC1 and flash M4 (Sectors 0..74, M0+ preserved)
make flash_M4
```

### Manual Alternatives (OBC M4)
- **Using `flash_wdt_safe.sh` directly:**
  ```bash
  bash ./flash_wdt_safe.sh nuttx/nuttx.bin 0x08000000 0 74
  ```
- **Using `STM32_Programmer_CLI` (only if external WDT on PB8 is disabled/jumpered):**
  ```bash
  STM32_Programmer_CLI -c port=SWD -w nuttx/nuttx.bin 0x08000000 -v -hardRst
  ```

### Verify OBC M4 Console
Connect a 3.3 V USB-UART adapter to **USART1 (`PA9` TX, `PA10` RX, GND)** at **`115200 8N1`**:
- Confirm MT25Q 128 MB NOR flash mounts (`/dev/hk1`, `/dev/hk2`, `/dev/adcs`, `/dev/cam_rgb`, `/dev/cam_nir`, `/dev/epdm`, etc.).
- Confirm `launcher_main` boots M0+ and starts `littlefs` (priority 90) and `obc_main` (priority 110).
- On camera capture, `[CAMERA SUMMARY]` prints `ore=0 | rb_drops=0` with full RGB & NIR sizes.

---

## 5. Part B — Flashing Satellite Radio Cortex-M0+

Run from the repository root (connect ST-LINK to Satellite **STM32WL55JC1**):

```bash
# 1. Build Satellite_M0+/Com_sat/satellite.bin (CPU2)
make build_sat_m0

# 2. Flash to 0x08032000 (Sectors 100..127, M4 & Sector 99 preserved)
make flash_M0
```

### Manual Alternatives (Satellite M0+)
- **Using `flash_wdt_safe.sh` directly:**
  ```bash
  bash ./flash_wdt_safe.sh Satellite_M0+/Com_sat/satellite.bin 0x08032000 100 127
  ```
- **Using `STM32_Programmer_CLI` (if WDT is disabled):**
  ```bash
  STM32_Programmer_CLI -c port=SWD -w Satellite_M0+/Com_sat/satellite.bin 0x08032000 -v -hardRst
  ```

### Verify Satellite M0+
M0+ logs over **USART1** (via shared SRAM2 `radio_log` printed by OBC M4 console, or direct M0+ UART):
- Should print `FW-ID: SAT-G3RUH-UPLINK8` and cycle `CW1 -> 50s LISTEN -> CW2 -> 50s LISTEN`.

---

## 6. Part C — Flashing Ground Station (GS) M0+ & Running GS Software

Connect ST-LINK to the **Ground Station STM32WL55JC2** board:

```bash
# 1. Build Ground_Station/gs_m0plus.bin (High-Power +22 dBm path)
make build_gs

# 2. Flash to 0x08032000 (Sectors 100..127) and boot CPU2 via PWR_CR4_C2BOOT
make flash_GS
```

> [!NOTE]
> `make flash_GS` tries `STM32_Programmer_CLI` first and falls back to `OpenOCD`, then writes `0x00008000` to `PWR_CR4` (`0x5800040C`) to boot CPU2 (`C2BOOT`). If your GS board's CPU1 is blank, make sure CPU1 is also flashed with `make flash_M4` (the same `nuttx.bin` works on both JC1 and JC2) or power-cycle after flashing.

### Running the Ground Station GUI
- **Python GS GUI (Linux / macOS / Windows):**
  ```bash
  cd Ground_Station
  pip3 install -r requirements.txt
  cd ..
  ./Run_GS_Linux.sh
  # or: python3 Ground_Station/gs_communicator.py
  ```
- **Legacy C# GUI (`Open Birds Operation.exe`, Windows / Mono):**
  ```bash
  make legacy_gs_gui
  ```

---

## 7. Part D — Flashing ADCS / Mission Bus Board (`MSN_BUS` — STM32F427VIT6)

Connect ST-LINK to the **ADCS / MSN_BUS STM32F427VIT6** board:

```bash
# 1. Configure and build MSN_BUS inside nuttx/
cd nuttx
make distclean
./tools/configure.sh -l stm32f427-custom:msn_bus
make -j$(nproc)
```

### Flash `nuttx/nuttx.bin` to `0x08000000` (choose one tool)
```bash
# Option 1: st-flash
st-flash --reset write nuttx.bin 0x08000000

# Option 2: OpenOCD
openocd -f interface/stlink.cfg -f target/stm32f4x.cfg \
  -c "program nuttx.bin 0x08000000 verify reset exit"

# Option 3: STM32_Programmer_CLI
STM32_Programmer_CLI -c port=SWD -w nuttx.bin 0x08000000 -v -rst
```

### Verify `MSN_BUS` Debug Console
Connect FTDI USB-UART to **`USART2` (`PA2` TX, `PA3` RX, GND)** at **`115200 8N1`**:
- Boot log: `[READY] Always waiting for OBC handshake 'MSN' -> command 0xCA`
- During camera capture: `[CAM] EOI forwarded -> pausing 2500 ms for OBC partition switch` and `[PROGRESS] RX: ... | Dropped: 0 B`.

---

## 8. Part E — Flashing EPDM Payload Board (STM32F427VIT6)

Connect ST-LINK to the **EPDM STM32F427VIT6** board:

```bash
cd nuttx
make distclean
./tools/configure.sh -l stm32f427-custom:epdm
make -j$(nproc)
```

### Flash `nuttx/nuttx.bin` to `0x08000000` (choose one tool)
```bash
# Option 1: st-flash
st-flash --reset write nuttx.bin 0x08000000

# Option 2: OpenOCD
openocd -f interface/stlink.cfg -f target/stm32f4x.cfg \
  -c "program nuttx.bin 0x08000000 verify reset exit"

# Option 3: STM32_Programmer_CLI
STM32_Programmer_CLI -c port=SWD -w nuttx.bin 0x08000000 -v -rst
```

> [!IMPORTANT]
> On the EPDM board, **`USART3` must remain disabled** in config because `PD8`/`PD9` are RM3100 power-enable GPIOs (`EN4`/`EN3`). Debug console is on **`UART7` (`PE8` TX, `PE7` RX)** at **`115200 8N1`** (not `USART2`).

---

## 9. Part F — Flashing Camera Controller Board (`camera_MSN2` — STM32F427VIT6)

Connect ST-LINK to the **Camera Controller STM32F427VIT6** board:

```bash
cd nuttx
make distclean
./tools/configure.sh -l stm32f427-custom:camera_msn2
make -j$(nproc)
```

### Flash `nuttx/nuttx.bin` to `0x08000000` (choose one tool)
```bash
# Option 1: st-flash
st-flash --reset write nuttx.bin 0x08000000

# Option 2: OpenOCD
openocd -f interface/stlink.cfg -f target/stm32f4x.cfg \
  -c "program nuttx.bin 0x08000000 verify reset exit"

# Option 3: STM32_Programmer_CLI
STM32_Programmer_CLI -c port=SWD -w nuttx.bin 0x08000000 -v -rst
```

### Verify `camera_MSN2` Debug Console
Connect FTDI USB-UART to **`USART2` (`PA2` TX, `PA3` RX, GND)** at **`115200 8N1`**:
- Boot log: `[CAM_BOARD] Boot OK. Always waiting for command (0xCA / CAM / SNAP)...`
- During capture: `[RGB] UART Image Transfer Complete (... B, dropped=0)!` followed by 2.0 s delay and `[NIR] UART Image Transfer Complete (... B, dropped=0)!`.

---

## 10. Mandatory Cleanup After Flashing STM32F427 Boards

After you finish building/flashing `MSN_BUS`, `EPDM`, and `camera_MSN2`, **restore `nuttx/.config` back to the STM32WL55JC OBC** so the top-level `Makefile` doesn't accidentally build an F427 binary for `flash_M4`:

```bash
cd ..   # back to repository root
make -C nuttx distclean
make configure_m4
make build_m4
```

---

## 11. Debug Console Pinout Summary (All Boards — 115200 8N1)

| Board / Core | Console UART | TX Pin | RX Pin | Notes |
|:---|:---|:---|:---|:---|
| **OBC (M4 + M0+ logs)** | `USART1` | `PA9` | `PA10` | ST-LINK VCP (`/dev/ttyACM0`) goes to `LPUART1`, **not** `USART1` |
| **Ground Station (GS)** | `USART1` / `UART2` | `PA9` / `PA2` | `PA10` / `PA3` | Connected via USB-UART / ST-LINK VCP depending on board jumper |
| **ADCS (`MSN_BUS`)** | `USART2` | `PA2` | `PA3` | FTDI 3.3 V debug header |
| **Camera (`camera_MSN2`)** | `USART2` | `PA2` | `PA3` | FTDI 3.3 V debug header |
| **EPDM** | `UART7` | `PE8` | `PE7` | FTDI 3.3 V debug header (`USART2` is NOT EPDM console) |

---

## 12. Post-Flash End-to-End Test Checklist

1. Flash **OBC M4** (`make flash_M4`), **Satellite M0+** (`make flash_M0`), **GS M0+** (`make flash_GS`), **ADCS** (`msn_bus`), **Camera** (`camera_msn2`), and **EPDM** (`epdm`).
2. Power up Satellite and confirm OBC `USART1` prints MT25Q JEDEC ID `0x20 0xBA 0x21`, M0+ handshake `OK`, and live ADC1/ADC2/IMU scans.
3. Run a **Camera Capture** (`53 04 CC 5E BD ...`) and verify on OBC `USART1`:
   - `[CAMERA SUMMARY] LPUART1 RX=... B | ore=0 | rb_drops=0 | RGB rx=... B flash=+... B | NIR rx=... B flash=+... B`
   - Both `ore=0` and `rb_drops=0` must be **zero**.
4. Download **Data 1 & Data 2** from `CAM_RGB` (`0x04800000`) and `CAM_NIR` (`0x05800000`) via GS and verify full uncorrupted JPEG rendering.
5. Run **ADCS** (`53 03 ...`) and **EPDM** (`53 05 ...`) missions and verify `/mnt/adcs/adcs.bin` (`966 B` per run) and `/mnt/epdm/epdm.bin` download cleanly.

---

## 13. Troubleshooting

| Symptom | Cause | Fix |
|:---|:---|:---|
| `Error: libusb_open() failed` or ST-LINK busy | VS Code Cortex-Debug or another OpenOCD/STM32CubeProgrammer session holds ST-LINK | Close debug session / other programmer GUI, then retry |
| Target resets continuously mid-flash on Satellite WL55 | External 1.6 s watchdog on `PB8` tripped | Always use `make flash_M4` / `make flash_M0` (runs `flash_wdt_safe.sh`), not raw `openocd` or `st-flash` |
| Board is silent on `USART1` after a chip erase | `FLASH_ACR.EMPTY` bit is set, booting ST ROM bootloader | Unplug and replug power once, or run `make flash_M4` which clears `FLASH_ACR.EMPTY` |
| Wrong architecture / HardFault right after flashing | `nuttx/.config` was left on `stm32f427-custom:*` when building for WL55 (or vice versa) | Run `make -C nuttx distclean` and reconfigure for the exact target board before building |
