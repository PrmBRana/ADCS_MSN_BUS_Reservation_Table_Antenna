#!/usr/bin/env bash
set -euo pipefail

# Watchdog-safe OpenOCD flasher for STM32WL55 with external 1.6 s WDT on PB8.
# Usage: flash_wdt_safe.sh <bin_file> <base_addr_hex> <start_sector> <end_sector>

if [ $# -ne 4 ]; then
    echo "Usage: $0 <bin_file> <base_addr_hex> <start_sector> <end_sector>"
    exit 1
fi

BIN_FILE="$1"
BASE_ADDR="$2"
START_SEC="$3"
END_SEC="$4"

if [ ! -f "$BIN_FILE" ]; then
    echo "[ERROR] Binary not found: $BIN_FILE"
    exit 1
fi

TMP_DIR="$(mktemp -d /tmp/wl55_flash.XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

FILE_SIZE="$(stat -c '%s' "$BIN_FILE")"
CHUNK_SIZE=16384
NUM_CHUNKS=$(( (FILE_SIZE + CHUNK_SIZE - 1) / CHUNK_SIZE ))

TCL_FILE="$TMP_DIR/flash.tcl"

cat > "$TCL_FILE" <<'EOF'
gdb_port disabled
tcl_port disabled
telnet_port disabled

proc safe_pins_and_kick_wdt {} {
    # Enable GPIOA + GPIOB clocks
    mww 0x5800004C [expr {[mrw 0x5800004C] | 0x00000003}]
    # Keep PA8 (EN_UNREG) & PA15 (BURNER_SIGNAL) LOW + pull-down while halted
    mww 0x48000018 0x81000000
    mww 0x48000000 [expr {([mrw 0x48000000] & ~0xC0030000) | 0x40010000}]
    mww 0x4800000C [expr {([mrw 0x4800000C] & ~0xC0030000) | 0x80020000}]
    mww 0x48000018 0x81000000
    # Ensure PB8 (External 1.6 s WDT WDI) is output and toggle HIGH -> LOW edge
    mww 0x48000400 [expr {([mrw 0x48000400] & ~0x00030000) | 0x00010000}]
    mww 0x48000418 0x00000100
    mww 0x48000418 0x01000000
    # Reload internal IWDG too
    mww 0x40003000 0x0000AAAA
}

proc halt_and_prep {} {
    halt 500
    safe_pins_and_kick_wdt
    # Freeze internal watchdogs during debug halt & clear sticky flash errors
    mww 0xE004203C 0x00001800
    mww 0xE0042040 0x00001800
    mww 0x58004010 0x0000C3FB
    mww 0x58004060 0x0000C3FB
    # Clean CPU state for flash write algorithm
    reg xpsr 0x01000000
    reg msp 0x20004000
    reg sp 0x20004000
    reg primask 1
}

init
adapter speed 1800
halt_and_prep
flash probe 0
safe_pins_and_kick_wdt
EOF

# Erase sectors in batches of 8 (~180 ms per batch << 1.6 s WDT timeout)
sec="$START_SEC"
while [ "$sec" -le "$END_SEC" ]; do
    batch_end=$(( sec + 7 ))
    if [ "$batch_end" -gt "$END_SEC" ]; then
        batch_end="$END_SEC"
    fi
    cat >> "$TCL_FILE" <<EOF
safe_pins_and_kick_wdt
flash erase_sector 0 $sec $batch_end
safe_pins_and_kick_wdt
EOF
    sec=$(( batch_end + 1 ))
done

# Split binary into 16 KB chunks and write + verify each chunk while kicking PB8
base_dec=$(( BASE_ADDR ))
for (( i = 0; i < NUM_CHUNKS; i++ )); do
    chunk_file="$TMP_DIR/chunk_${i}.bin"
    dd if="$BIN_FILE" of="$chunk_file" bs="$CHUNK_SIZE" skip="$i" count=1 status=none
    chunk_addr=$(printf '0x%08X' $(( base_dec + i * CHUNK_SIZE )))
    cat >> "$TCL_FILE" <<EOF
safe_pins_and_kick_wdt
reg xpsr 0x01000000
reg msp 0x20004000
reg sp 0x20004000
reg primask 1
flash write_image $chunk_file $chunk_addr bin
safe_pins_and_kick_wdt
verify_image $chunk_file $chunk_addr bin
safe_pins_and_kick_wdt
EOF
done

cat >> "$TCL_FILE" <<'EOF'
# Clear FLASH_ACR.EMPTY (bit 16) so CPU1 boots from Flash, not ST ROM bootloader
mww 0x58004000 [expr {[mrw 0x58004000] & ~0x10000}]
safe_pins_and_kick_wdt
reset run
exit
EOF

echo "[FLASH] $(basename "$BIN_FILE") ($FILE_SIZE B, $NUM_CHUNKS chunks) -> $BASE_ADDR (sectors $START_SEC..$END_SEC, PB8 WDT kept alive)..."

openocd -s /usr/share/openocd/scripts \
    -f interface/stlink-dap.cfg \
    -f target/stm32wlx.cfg \
    -f "$TCL_FILE" || \
openocd -s /usr/share/openocd/scripts \
    -f interface/stlink.cfg \
    -f target/stm32wlx.cfg \
    -f "$TCL_FILE"
