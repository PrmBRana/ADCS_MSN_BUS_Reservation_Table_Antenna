# The Little Satellite That Could: A Simple Book on How Our OBC, Mission Bus & Ground Station Work

*Written in plain, everyday language so anyone—from a new student to a flight engineer—can follow how a command travels from a laptop on Earth all the way to space sensors and back.*

---

## Chapter 1: Meet the Team (The Big Picture)

Imagine a small satellite in space as a **team of three workers** talking to a **controller on Earth**:

1. **Ground Station (The Mission Controller on Earth)** — A laptop running `Open_Birds_Operation.exe` connected to a UHF radio. It sends short 13-byte instructions into the sky and listens for replies, photos, and health reports.
2. **Satellite Radio Core — M0+ (The Ears and Mouth)** — A small, always-awake radio brain inside the satellite (`STM32WL55` CPU2). It listens for radio commands, checks that they are valid, says *"Got it!"*, and hands them to the main computer.
3. **Satellite Main OBC — M4 (The Captain)** — The main onboard computer (`STM32WL55` CPU1 running NuttX RTOS). It checks battery health, deploys the antenna, remembers scheduled tasks, and saves data in its main notebook (**FM-1 Flash**).
4. **Mission Bus / ADCS Board (The Specialist)** — A second board (`STM32F427VIT6`) that sleeps when not needed to save battery. When the Captain wakes it up, it takes photos (**Camera**), measures magnetic fields (**EPDM**), and measures spin/orientation (**ADCS**)—and keeps its own backup notebook (**FM-2 Flash**).

```mermaid
flowchart TD
    GS["Ground Station (Earth)<br/>Open_Birds_Operation.exe"]
    M0["M0+ Radio Core (Ears & Mouth)<br/>435.313 MHz RX / 437.375 MHz TX"]
    IPC["Shared Mailbox (SRAM2)<br/>4 KB @ 0x20008000"]
    M4["M4 Main OBC (The Captain)<br/>NuttX RTOS"]
    FM1["FM-1: Main Notebook<br/>128 MB Flash (11 Folders)"]
    MSN["Mission Bus / ADCS (The Specialist)<br/>STM32F427VIT6"]
    FM2["FM-2: Backup Notebook<br/>SPI3 Flash (128 MB, Same 11 Folders)"]

    GS <-->|"Radio Waves"| M0
    M0 <--> IPC
    IPC <--> M4
    M4 <--> FM1
    M4 <-->|"Serial Wire ('MSN' Handshake)"| MSN
    MSN <--> FM2
```

---

## Chapter 2: On Earth — How the Ground Station Works

On the operator's computer (`Open_Birds_Operation.exe`), everything starts in the **Command List** (`commandList.cs`). To keep things tidy, the Command List is split into **two pages**:

- **Page 1: OBC Commands (FM-1)** — Commands meant for the Captain (OBC): checking health (`HK_1`, `HK_2`), pinging (`PING`), deploying the antenna, erasing OBC flash (`FM-1`), or copying data from OBC to the Mission Bus backup (`FM-2 Copy`).
- **Page 2: Mission Bus Commands (FM-2)** — Commands meant for the Specialist (Mission Bus): taking a Camera photo, running ADCS or EPDM, downloading backup files from `FM-2`, or erasing `FM-2`.

### Choosing "Packets" vs. "Run After Time"
On the main screen (`operationMain.cs`), the software knows what kind of command you picked:
- **If you picked a Download command (`1D`)**: You can choose **Skip**, **Start Address**, and **Pkts(Dec)** (how many 128-byte packets you want to download). The timer box stays off so you never accidentally overwrite a packet count.
- **If you picked an EPDM (`05`), ADCS (`03`), or Camera (`04`) mission command**: The **`After(s):`** checkbox turns on!
  - Leave it **unchecked** → the last 4 bytes are `00 00 00 00` (**Instant** — run right away).
  - **Check it** and type a number (for example `60` or `0x3C`) → it shows **`Run after 1m`** and puts `00 00 00 3C` in the last 4 bytes.
  - Click **`Last`** anytime to bring back the last delay time you used so you can quickly edit it.

---

## Chapter 3: Through the Air — The Radio Core (M0+)

When you click **Transmit**, your 13-byte command (always starting with `0x53`) flies through the air at **435.313 MHz**.

1. **Checking the Envelope**: The M0+ radio core catches the signal, checks the CRC (like checking a wax seal to make sure no bits got scrambled by noise), and reads the command bytes.
2. **Sending an ACK**: If it recognizes the command, M0+ immediately radios back **"ACK Accepted"** to Earth.
3. **Passing the Note to the Captain**: M0+ drops the 13-byte command into a shared 4 KB mailbox in memory (`SRAM2` at `0x20008000`) and rings a doorbell (`IPCC` interrupt) to wake up the M4 Captain.
4. **Talking Back to Earth**: When the M4 Captain finishes (or hands back 128-byte data packets), M0+ broadcasts them back to Earth at **437.375 MHz**.

---

## Chapter 4: The Captain's Daily Routine (M4 OBC)

The M4 OBC (`apps/examples/OBC_main/main.c`) is always busy keeping the satellite alive and organized:

### 4.1 Checking Health Every 90 Seconds
Every 90 seconds, the Captain reads voltages, temperatures, magnetic field, and spin rate, updates the live radio beacon, and saves a record into **FM-1** (`/dev/hk1` and `/dev/hk2`).

### 4.2 Opening the Antenna (3 Tries Over 3 Days)
When a satellite is first released from a rocket, its antenna is folded up. It must wait safely before opening:
1. On power-on, the Captain checks a special flag (`ANT_FLAG`) saved in **two places** (Internal Flash Page 99 and External `/mnt/imp_flags/flags.bin`).
2. If `ANT_FLAG == 0`, the Captain keeps the radio quiet for **30 minutes**, then turns on the burn wire (`PA8` + `PA15`) for **10 seconds** to melt the tie and release the antenna.
3. To be extra sure the antenna truly opened, the Captain does **not** set `ANT_FLAG = 1` on the first try! Instead, it counts `ant_deploy_count` (`1`, then `2`, then `3`). Every **24 hours**, the satellite triggers a **24-hour Global Reset (`PA11`)**, reboots, and tries again. Only after **count == 3** (3 days) does it permanently set `ANT_FLAG = 1`.

---

## Chapter 5: The Alarm Clock & Bookmark (`RSV_Table` & `Seek_Pointer`)

What if you want the satellite to take a photo **1 minute later** when it flies over a specific city, instead of right now? That is what **Reservation** is for!

1. **Writing in the To-Do Notebook (`RSV_Table`)**:
   - When the Captain sees a Camera, ADCS, or EPDM command whose last 4 bytes are greater than zero (like `00 00 00 3C` = 60 seconds), it does **not** run it immediately.
   - Instead, it writes the command into `/mnt/rsv_table/rsv.bin` in **first-come, first-served order** (the 1st command is Priority 1, the 2nd is Priority 2, and so on).

2. **Using a Bookmark (`Seek_Pointer`)**:
   - Imagine reading a 100-page to-do book: if you didn't use a bookmark, every time you woke up you would start from Page 1 and repeat yesterday's chores forever!
   - `/mnt/seek_ptr/seek.bin` is that **bookmark**. It remembers `read_index` (which entry in `rsv.bin` is next).
   - When the Captain checks the clock and sees the next entry's time has arrived:
     1. **First**, it moves the bookmark forward (`read_index++`) and saves `seek.bin` to flash.
     2. **Then**, it runs the Camera, ADCS, or EPDM mission.
   - Because the bookmark moves *before* the mission starts, even if the satellite reboots mid-mission, it will **never** get stuck re-running an old command.

---

## Chapter 6: Waking the Specialist (Mission Bus / ADCS Board)

To save battery, the **Mission Bus / ADCS board (`STM32F427VIT6`)** stays completely powered OFF until needed.

1. **The Secret Knock (`"MSN"`)**: The Captain switches on the power rails (`PA0` 5V, `PA12` 3.3V, `PC13` enable) and sends `"MSN"` over serial (`LPUART1` → `UART7` at 115200 bps). When the Mission Bus echoes `"MSN"`, both sides know the line is ready.
2. **Doing the Job**:
   - **ADCS**: Reads the onboard Magnetometer (`SPI1`, `PA4`) and Gyroscope (`SPI4`, `PE4`) once per second for 1 minute.
   - **Camera**: Powers on `PB12` and triggers the OpenMV RGB + NIR cameras over `UART8`, receiving two JPEG photos (`FF D8 ... FF D9`).
   - **EPDM**: Powers on `PB13`/`PB14` and collects quad-magnetometer data over `UART4`.
3. **Two Notebooks Are Better Than One (Dual Storage)**:
   - At boot (`stm32_bringup.c`), the ADCS board reads the **JEDEC ID (`0x9F`)** on **SPI3 (`PC10/PC11/PC12`, `CS=PA15`)** to confirm its 128 MB Micron flash chip (`0x20 0xBA/BB 0x21`) and sets up the **exact same 11 partitions** as the OBC.
   - Whenever ADCS, Camera, or EPDM captures real data, it saves a copy in its own **FM-2 Backup Flash (SPI3)** *and* streams the data to the Captain (OBC) to save in **FM-1**.

---

## Chapter 7: The Two Notebooks (`FM-1` vs. `FM-2`)

Both **FM-1 (OBC)** and **FM-2 (ADCS SPI3)** organize their 128 MB memory into the exact same 11 folders (LittleFS partitions):

| Folder (Partition) | Size | What It Stores | FM-1 Erase | FM-2 Erase | FM-2 Copy (`OBC→ADCS`) | FM-2 Download |
|:---|:---|:---|:---|:---|:---|:---|
| `HK_1` | 32 MB | Voltages & Temperatures | `53 01 1E D1 F3` | `53 01 1E D3 F3` | `53 01 1C D3 F3` | `53 01 1D D3 F3` |
| `HK_2` | 32 MB | Mag & Gyro Health | `53 01 1E D1 FA` | `53 01 1E D3 FA` | `53 01 1C D3 FA` | `53 01 1D D3 FA` |
| `ADCS_MSN` | 8 MB | 1-min ADCS Sensor Data | `53 01 1E D2 F8` | `53 01 1E D4 F8` | Auto Dual Storage | `53 01 1D D4 F8` |
| `CAM_RGB` | 16 MB | Color JPEG Photos | `53 01 1E D2 F6` | `53 01 1E D4 F6` | Auto Dual Storage | `53 01 1D D4 F5` |
| `CAM_NIR` | 16 MB | Near-Infrared Photos | `53 01 1E D2 F5` | `53 01 1E D4 F5` | Auto Dual Storage | `53 01 1D D4 F6` |
| `EPDM_MSN` | 8 MB | Quad-Mag Science Data | `53 01 1E D2 F7` | `53 01 1E D4 F7` | Auto Dual Storage | `53 01 1D D4 F7` |
| `DP-M_MSN` | 8 MB | Digipeater Messages | `53 01 1E D2 FB` | `53 01 1E D4 FB` | — | — |
| `RSV_Table` | 2 MB | Scheduled Future Tasks | `53 01 1E D1 F4` | `53 01 1E D3 F4` | `53 01 1C D3 F4` | `53 01 1D D3 F4` |
| `Imp_Flags` | 2 MB | Lifetime Days & Antenna | `53 01 1E D1 F1` | `53 01 1E D3 F1` | `53 01 1C D3 F1` | `53 01 1D D3 F1` |
| `Part_Size` | 2 MB | Partition Size Metadata | — | — | — | — |
| `Seek_Ptr` | 2 MB | Reservation Bookmark | `53 01 1E D1 F0` | `53 01 1E D3 F0` | `53 01 1C D3 F0` | `53 01 1D D3 F0` |

- **FM-1 Erase (`1E D1/D2`)**: OBC formats its own partition.
- **FM-2 Erase (`1E D3/D4`)**: OBC tells the ADCS board to format its SPI3 backup partition.
- **FM-2 Copy (`1C D3`)**: OBC reads its `HK_1`, `HK_2`, `Imp_Flags`, `RSV_Table`, or `Seek_Ptr` and sends a copy to ADCS to store in `FM-2`.
- **FM-2 Download (`1D D3/D4`)**: OBC asks ADCS to read packets from `FM-2` (SPI3) and sends them down to Earth via M0+.

---

## Chapter 8: Building & Flashing Cheat Sheet

- **Satellite OBC (M4 + M0+)**:
  ```bash
  make build_sat_m0 build_m4
  make flash_M4
  make flash_M0
  ```
- **ADCS / Mission Bus Board (`STM32F427VIT6`)**:
  ```bash
  cd nuttx
  make distclean && ./tools/configure.sh -l stm32f427-custom:msn_bus && make -j$(nproc)
  st-flash --reset write nuttx.bin 0x08000000
  cd .. && make -C nuttx distclean && make configure_m4
  ```
- **Ground Station (`Open_Birds_Operation.exe`)**:
  ```bash
  make -C Ground_Station/Desktop_GS_SOFTWARE-20261101T100316Z-1-001/Desktop_GS_SOFTWARE/NAST_GS_CODE
  ```
