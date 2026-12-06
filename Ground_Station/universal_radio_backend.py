#!/usr/bin/env python3
"""
Universal Radio & GNU Radio Backend for Antarikchya Pratisthan Nepal GS.

Detects and interfaces with:
  - Pluto+ / ADALM-PLUTO (via libiio + GNU Radio gmsk4800_gr_satellites_pluto.py)
  - TX+RX SoapySDR radios (HackRF, LimeSDR, USRP, BladeRF, XTRX, Sidekiq)
  - RX-only SoapySDR radios (RTL-SDR, Airspy, AirspyHF, SDRplay, MiriSDR)
  - Already-running GNU Radio TCP flowgraph (127.0.0.1:8001/8002/8003)
  - Hardware STM32WL55JC2 USB-Serial GS radios (/dev/ttyUSB*, /dev/ttyACM*, COM*)

Reuses AX.25 + CRC-16 + HDLC + NRZ-I + G3RUH framing from pluto_gs_bridge.py.
"""

import json
import os
import re
import socket
import struct
import subprocess
import sys
import threading
import time

try:
    from pluto_gs_bridge import encode_rf_packet, G3RUHAX25Decoder
except ImportError:
    _THIS_DIR = os.path.dirname(os.path.abspath(__file__))
    if _THIS_DIR not in sys.path:
        sys.path.insert(0, _THIS_DIR)
    from pluto_gs_bridge import encode_rf_packet, G3RUHAX25Decoder


# Complete command shortcuts matching gs_communicator.py buttons & quick bar
SHORTCUT_COMMANDS = {
    "DC": bytes.fromhex("53 04 CC 5E BE 00 D0 00 00 00 00 00 45"),
    "DUMMY": bytes.fromhex("53 04 CC 5E BE 00 D0 00 00 00 00 00 45"),
    "CAMON": bytes.fromhex("53 04 CC 5E BD 00 00 00 00 00 00 00 00"),
    "CAM": bytes.fromhex("53 04 CC 5E BD 00 00 00 00 00 00 00 00"),
    "ADCS": bytes.fromhex("53 03 CC 5E BD 00 00 00 00 00 00 00 00"),
    "EPDM": bytes.fromhex("53 05 CC 5E BD 00 00 00 00 00 00 00 00"),
    "HK1": bytes.fromhex("53 01 1D D1 F2 00 00 00 00 00 00 00 01"),
    "HK2": bytes.fromhex("53 01 1D D1 F3 00 00 00 00 00 00 00 01"),
    "PING": bytes.fromhex("53 01 1D D1 F5 00 00 00 00 00 00 00 01"),
    "ANTDEPLOY": bytes.fromhex("53 01 DE EF AA 00 00 00 00 00 00 00 00"),
    "ANTRESET": bytes.fromhex("53 01 DE EF AB 00 00 00 00 00 00 00 00"),
    "ANTSET": bytes.fromhex("53 01 DE EF AC 00 00 00 00 00 00 00 00"),
}

# Map SoapySDR driver -> (optimal resamp_factor at 48 kS/s baseband, tx_capable)
SOAPY_DRIVER_MAP = {
    "uhd": (20, True),
    "bladerf": (20, True),
    "lime": (50, True),
    "hackrf": (40, True),
    "plutosdr": (20, True),
    "xtrxsoapy": (20, True),
    "sidekiq": (20, True),
    "rtlsdr": (20, False),
    "airspy": (50, False),
    "airspyhf": (16, False),
    "sdrplay": (42, False),
    "miri": (20, False),
    "osmosdr": (20, False),
    "redpitaya": (20, False),
    "rfspace": (20, False),
}

IGNORED_SOAPY_DRIVERS = {"audio", "remote"}

DEFAULT_GNU_DIR = "/home/ranaroot/Desktop/GNU"


def _tcp_open(host: str, port: int, timeout: float = 0.35) -> bool:
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    try:
        sock.connect((host, port))
        return True
    except OSError:
        return False
    finally:
        try:
            sock.close()
        except OSError:
            pass


def parse_iio_pluto_output(text: str):
    """Return list of Pluto+ / ADALM-PLUTO radio dicts parsed from `iio_info -s`."""
    results = []
    seen_uris = set()
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        low = line.lower()
        if any(tok in low for tok in ("pluto", "ad936", "analog devices", "adalm")):
            m = re.search(r"\[([^\]]+)\]\s*$", line)
            uri = m.group(1).strip() if m else ""
            if uri and not uri.startswith("local:") and uri not in seen_uris:
                seen_uris.add(uri)
                results.append(
                    {
                        "kind": "gnuradio_pluto",
                        "driver": "pluto",
                        "uri": uri,
                        "dev_args": "",
                        "resamp": 20,
                        "tx": True,
                        "port": "",
                        "label": f"SDR: Pluto+ ({uri}) [TX+RX]",
                    }
                )
    return results


def parse_soapy_find_output(text: str):
    """Return list of SoapySDR RF radio dicts parsed from `SoapySDRUtil --find`."""
    devices = []
    current = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line.startswith("Found device "):
            if current:
                devices.append(current)
            current = {}
            continue
        if current is not None and "=" in line:
            k, v = line.split("=", 1)
            current[k.strip().lower()] = v.strip()
    if current:
        devices.append(current)

    rf_list = []
    for dev in devices:
        drv = dev.get("driver", "").lower()
        if not drv or drv in IGNORED_SOAPY_DRIVERS:
            continue
        resamp, tx_capable = SOAPY_DRIVER_MAP.get(drv, (20, False))
        desc = dev.get("label") or dev.get("product") or dev.get("device") or drv.upper()
        cap_tag = "TX+RX" if tx_capable else "RX-only"
        rf_list.append(
            {
                "kind": "gnuradio_soapy_txrx" if tx_capable else "gnuradio_soapy_rx",
                "driver": drv,
                "uri": "",
                "dev_args": "",
                "resamp": resamp,
                "tx": tx_capable,
                "port": "",
                "label": f"SDR: {desc} ({drv}) [{cap_tag}]",
            }
        )
    return rf_list


def _probe_pluto_radios():
    found = []
    try:
        res = subprocess.run(
            ["iio_info", "-s"],
            capture_output=True,
            text=True,
            timeout=1.5,
            check=False,
        )
        found.extend(parse_iio_pluto_output((res.stdout or "") + "\n" + (res.stderr or "")))
    except (FileNotFoundError, subprocess.SubprocessError):
        pass

    known_uris = {item["uri"] for item in found}
    for ip in ("192.168.2.1", "192.168.3.1"):
        uri = f"ip:{ip}"
        if uri not in known_uris and _tcp_open(ip, 30431, timeout=0.3):
            found.append(
                {
                    "kind": "gnuradio_pluto",
                    "driver": "pluto",
                    "uri": uri,
                    "dev_args": "",
                    "resamp": 20,
                    "tx": True,
                    "port": "",
                    "label": f"SDR: Pluto+ ({uri}) [TX+RX]",
                }
            )
    return found


def _probe_soapy_radios():
    try:
        res = subprocess.run(
            ["SoapySDRUtil", "--find"],
            capture_output=True,
            text=True,
            timeout=3.0,
            check=False,
        )
        return parse_soapy_find_output((res.stdout or "") + "\n" + (res.stderr or ""))
    except (FileNotFoundError, subprocess.SubprocessError):
        return []


def _list_system_serial_ports():
    try:
        import serial.tools.list_ports

        return [p.device for p in serial.tools.list_ports.comports()]
    except Exception:
        return []


def scan_all_radios(serial_ports=None, check_tcp=True):
    """
    Scan all available satellite communication radios:
      1. Pluto+ / PlutoSDR (IIO -> GNU Radio)
      2. SoapySDR RF devices (HackRF, LimeSDR, USRP, BladeRF, RTL-SDR, Airspy, SDRplay)
      3. Running GNU Radio TCP endpoint (127.0.0.1:8001/8002/8003)
      4. STM32WL55 USB Serial GS ports
      5. Manual GNU Radio TCP fallback entry
    """
    radios = []

    radios.extend(_probe_pluto_radios())
    radios.extend(_probe_soapy_radios())

    tcp_rx_online = _tcp_open("127.0.0.1", 8002, timeout=0.25) if check_tcp else False
    tcp_tx_online = _tcp_open("127.0.0.1", 8001, timeout=0.25) if check_tcp else False
    if tcp_rx_online:
        radios.append(
            {
                "kind": "gnuradio_tcp",
                "driver": "tcp",
                "uri": "",
                "dev_args": "",
                "resamp": 20,
                "tx": tcp_tx_online,
                "port": "",
                "online": True,
                "label": "GNU Radio TCP (127.0.0.1:8001/8002/8003) [ONLINE]",
            }
        )

    if serial_ports is None:
        serial_ports = _list_system_serial_ports()

    for sp in serial_ports:
        radios.append(
            {
                "kind": "serial",
                "driver": "serial",
                "uri": "",
                "dev_args": "",
                "resamp": 0,
                "tx": True,
                "port": sp,
                "label": f"Serial GS: {sp}",
            }
        )

    if not tcp_rx_online:
        radios.append(
            {
                "kind": "gnuradio_tcp",
                "driver": "tcp",
                "uri": "",
                "dev_args": "",
                "resamp": 20,
                "tx": True,
                "port": "",
                "online": False,
                "label": "GNU Radio TCP (127.0.0.1:8001/8002/8003)",
            }
        )

    return radios


def pick_best_radio(radios):
    """
    Priority order:
      1. TX+RX SDR (Pluto+ or HackRF/LimeSDR/USRP/BladeRF)
      2. Hardware Serial GS (STM32WL55JC2 USB/ACM)
      3. RX-only SDR (RTL-SDR/Airspy/SDRplay)
      4. Already-online GNU Radio TCP session
      5. First entry
    """
    if not radios:
        return None

    for r in radios:
        if r["kind"] in ("gnuradio_pluto", "gnuradio_soapy_txrx"):
            return r
    for r in radios:
        if r["kind"] == "serial":
            return r
    for r in radios:
        if r["kind"] == "gnuradio_soapy_rx":
            return r
    for r in radios:
        if r["kind"] == "gnuradio_tcp" and r.get("online"):
            return r
    return radios[0]


def parse_command_to_payload(text: str):
    """Parse GUI text/shortcut command into (tag, payload_bytes) or (tag, None)."""
    raw = text.strip()
    if not raw:
        return None, None
    up = raw.upper()
    if up in ("STATUS", "S"):
        return "STATUS", None
    if up in SHORTCUT_COMMANDS:
        return up, SHORTCUT_COMMANDS[up]
    if up.startswith("HEX "):
        try:
            return up, bytes.fromhex(up[4:].strip())
        except ValueError:
            return f"INVALID_HEX:{raw}", None
    try:
        return up, bytes.fromhex(up)
    except ValueError:
        return f"UNKNOWN:{raw}", None


class UniversalGnuRadioLink:
    """
    Connects gs_communicator.py directly to GNU Radio (TCP :8001 TX / :8002 RX / :8003 CW),
    auto-launching the matching flowgraph and Gpredict Doppler bridge when an SDR is chosen.
    """

    def __init__(
        self,
        radio_info: dict,
        rx_queue,
        gr_host: str = "127.0.0.1",
        tx_port: int = 8001,
        rx_port: int = 8002,
        cw_port: int = 8003,
        gnu_dir: str = None,
        auto_launch: bool = True,
    ):
        self.radio_info = dict(radio_info or {})
        self.rx_queue = rx_queue
        self.gr_host = gr_host
        self.tx_port = int(tx_port)
        self.rx_port = int(rx_port)
        self.cw_port = int(cw_port)
        self.gnu_dir = gnu_dir or DEFAULT_GNU_DIR
        self.auto_launch = auto_launch

        self.kind = self.radio_info.get("kind", "gnuradio_tcp")
        self.tx_enabled = bool(self.radio_info.get("tx", True))
        self.is_open = False
        self.running = False

        self._tx_sock = None
        self._rx_sock = None
        self._cw_sock = None
        self._tx_lock = threading.Lock()
        self._procs = []

    def _emit(self, line: str):
        if self.rx_queue is not None:
            if not line.endswith("\n"):
                line += "\n"
            self.rx_queue.put(line)

    def _launch_sdr_stack_if_needed(self):
        if not self.auto_launch or self.kind == "gnuradio_tcp":
            return
        if _tcp_open(self.gr_host, self.rx_port, timeout=0.3):
            self._emit("[SDR-GS] GNU Radio TCP :8002 already active — attaching to running flowgraph.")
            return

        if not os.path.isdir(self.gnu_dir):
            raise RuntimeError(f"GNU Radio folder not found: {self.gnu_dir}")

        bridge_py = os.path.join(self.gnu_dir, "gpredict_doppler_bridge.py")
        if os.path.isfile(bridge_py) and not _tcp_open(self.gr_host, 4532, timeout=0.2):
            p_bridge = subprocess.Popen(
                [sys.executable, bridge_py],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.STDOUT,
                cwd=self.gnu_dir,
            )
            self._procs.append(p_bridge)
            self._emit("[SDR-GS] Started Gpredict Doppler bridge on 127.0.0.1:4532.")

        if self.kind == "gnuradio_pluto":
            fg_script = os.path.join(self.gnu_dir, "gmsk4800_gr_satellites_pluto.py")
            cmd = [sys.executable, fg_script]
            uri = self.radio_info.get("uri", "")
            if uri:
                cmd.extend(["--pluto-uri", uri])
        elif self.kind == "gnuradio_soapy_txrx":
            fg_script = os.path.join(self.gnu_dir, "gmsk4800_gr_satellites_any_radio_txrx.py")
            cmd = [
                sys.executable,
                fg_script,
                "--sdr-driver",
                self.radio_info.get("driver", "hackrf"),
                "--sdr-dev-args",
                self.radio_info.get("dev_args", ""),
                "--resamp-factor",
                str(self.radio_info.get("resamp", 20)),
            ]
        else:
            fg_script = os.path.join(self.gnu_dir, "gmsk4800_gr_satellites_any_radio.py")
            cmd = [
                sys.executable,
                fg_script,
                "--sdr-driver",
                self.radio_info.get("driver", "rtlsdr"),
                "--sdr-dev-args",
                self.radio_info.get("dev_args", ""),
                "--resamp-factor",
                str(self.radio_info.get("resamp", 20)),
            ]

        if not os.path.isfile(fg_script):
            raise RuntimeError(f"Flowgraph script not found: {fg_script}")

        self._emit(f"[SDR-GS] Launching GNU Radio flowgraph: {os.path.basename(fg_script)} ...")
        p_fg = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            cwd=self.gnu_dir,
        )
        self._procs.append(p_fg)

        deadline = time.monotonic() + 12.0
        while time.monotonic() < deadline:
            if _tcp_open(self.gr_host, self.rx_port, timeout=0.25):
                return
            if p_fg.poll() is not None:
                out = ""
                try:
                    out = (p_fg.stdout.read() or "").strip()
                except Exception:
                    pass
                tail = out.splitlines()[-8:] if out else []
                detail = "\n".join(tail) if tail else f"exit code {p_fg.returncode}"
                raise RuntimeError(f"GNU Radio flowgraph exited early:\n{detail}")
            time.sleep(0.25)

        raise RuntimeError(
            f"Timed out waiting for GNU Radio RX socket {self.gr_host}:{self.rx_port}"
        )

    def connect(self):
        try:
            self._launch_sdr_stack_if_needed()

            if self.tx_enabled:
                try:
                    self._tx_sock = socket.create_connection(
                        (self.gr_host, self.tx_port), timeout=2.5
                    )
                    self._tx_sock.settimeout(None)
                except OSError as e:
                    self._emit(
                        f"[SDR-GS] Warning: TX socket {self.gr_host}:{self.tx_port} unavailable ({e})."
                    )

            self._rx_sock = socket.create_connection(
                (self.gr_host, self.rx_port), timeout=3.0
            )
            self._rx_sock.settimeout(0.5)

            self.running = True
            self.is_open = True

            threading.Thread(target=self._rx_worker, daemon=True).start()
            threading.Thread(target=self._cw_worker, daemon=True).start()

            cap_txt = "TX+RX" if self.tx_enabled else "RX-only"
            self._emit(
                f"[SDR-GS] Connected ({self.radio_info.get('label', self.kind)}) | "
                f"{cap_txt} | RX={self.gr_host}:{self.rx_port}"
            )
        except Exception:
            self.close()
            raise

    def _dispatch_ax25_frame(self, ax25_body: bytes):
        if len(ax25_body) < 16:
            return
        dest = "".join(chr((b >> 1) & 0x7F) for b in ax25_body[0:6]).strip()
        dest_ssid = (ax25_body[6] >> 1) & 0x0F
        src = "".join(chr((b >> 1) & 0x7F) for b in ax25_body[7:13]).strip()
        src_ssid = (ax25_body[13] >> 1) & 0x0F
        payload = ax25_body[16:]

        self._emit(
            f"[SDR-RX] {src}-{src_ssid} -> {dest}-{dest_ssid} ({len(payload)} B payload)"
        )

        # 1. Check for camera photo chunk (14-byte 0xCA 0xFE / 0xFE 0xCA header)
        if len(payload) >= 14 and (
            (payload[0] == 0xCA and payload[1] == 0xFE)
            or (payload[0] == 0xFE and payload[1] == 0xCA)
        ):
            pkt_idx, total, offset, dlen = struct.unpack("<HHII", payload[2:14])
            data = payload[14 : 14 + dlen] if dlen > 0 else payload[14:]
            cam_obj = {
                "type": "CAMERA",
                "pkt": pkt_idx + 1,
                "total": total,
                "offset": offset,
                "len": len(data),
                "hex": data.hex().upper(),
            }
            self._emit(json.dumps(cam_obj))
            return

        # 2. Check for 128-byte HK / Flash telemetry packet (0x55 0xAA / 0xAA 0x55 @ offset 32)
        if len(payload) == 128 and (
            (payload[32] == 0x55 and payload[33] == 0xAA)
            or (payload[32] == 0xAA and payload[33] == 0x55)
        ):
            self._emit("[FLASH-HEX] " + " ".join(f"{b:02X}" for b in payload))
            return

        # 3. Check for ACK / NACK
        if len(payload) >= 1 and payload[0] in (0xAC, 0xEE, 0xAA):
            self._emit(
                json.dumps(
                    {
                        "type": "ACK",
                        "msg": f"SDR RX Byte0=0x{payload[0]:02X} ({len(payload)} B)",
                    }
                )
            )
            return
        if len(payload) >= 1 and payload[0] in (0xFF, 0x55):
            self._emit(
                json.dumps(
                    {
                        "type": "NACK",
                        "msg": f"SDR RX Byte0=0x{payload[0]:02X} ({len(payload)} B)",
                    }
                )
            )
            return

        # 4. General payload hex log
        self._emit("[RX-DOWNLINK] " + " ".join(f"{b:02X}" for b in payload))

    def _rx_worker(self):
        dec_norm = G3RUHAX25Decoder(invert=False)
        dec_inv = G3RUHAX25Decoder(invert=True)
        seen_hashes = []

        while self.running:
            if self._rx_sock is None:
                try:
                    s = socket.create_connection((self.gr_host, self.rx_port), timeout=2.0)
                    s.settimeout(0.5)
                    self._rx_sock = s
                except OSError:
                    time.sleep(1.0)
                    continue

            try:
                chunk = self._rx_sock.recv(1024)
                if not chunk:
                    raise OSError("RX socket closed by GNU Radio")
                for frame in dec_norm.feed_bytes(chunk) + dec_inv.feed_bytes(chunk):
                    h = hash(frame)
                    if h in seen_hashes:
                        continue
                    seen_hashes.append(h)
                    if len(seen_hashes) > 32:
                        seen_hashes.pop(0)
                    self._dispatch_ax25_frame(frame)
            except socket.timeout:
                continue
            except OSError as e:
                if self.running:
                    self._emit(f"[SDR-GS] RX connection lost ({e}); reconnecting...")
                try:
                    self._rx_sock.close()
                except Exception:
                    pass
                self._rx_sock = None
                time.sleep(0.5)

    def _cw_worker(self):
        noise_floor = None
        prev_on = None
        last_emit = 0.0

        while self.running:
            if self._cw_sock is None:
                try:
                    s = socket.create_connection((self.gr_host, self.cw_port), timeout=2.0)
                    s.settimeout(0.5)
                    self._cw_sock = s
                except OSError:
                    time.sleep(1.5)
                    continue

            try:
                chunk = self._cw_sock.recv(256)
                if not chunk:
                    raise OSError("CW socket closed")
                vals = [int.from_bytes(bytes([b]), "little", signed=True) for b in chunk]
                if not vals:
                    continue
                peak_db = max(vals)
                avg_db = sum(vals) / float(len(vals))
                if noise_floor is None:
                    noise_floor = avg_db
                elif peak_db < noise_floor + 6.0:
                    noise_floor = 0.9 * noise_floor + 0.1 * avg_db

                carrier_on = 1 if peak_db >= (noise_floor + 8.0) else 0
                now = time.monotonic()
                if carrier_on != prev_on or (now - last_emit) >= 0.5:
                    prev_on = carrier_on
                    last_emit = now
                    self._emit(
                        json.dumps({"type": "CWSIG", "on": carrier_on, "rssi": int(peak_db)})
                    )
            except socket.timeout:
                continue
            except OSError:
                try:
                    self._cw_sock.close()
                except Exception:
                    pass
                self._cw_sock = None
                time.sleep(1.0)

    def send_command_line(self, text: str) -> bool:
        tag, payload = parse_command_to_payload(text)
        if tag is None:
            return False

        if tag == "STATUS":
            cap = "TX+RX" if self.tx_enabled else "RX-only"
            self._emit(
                f"[SDR-GS] ONLINE | {self.radio_info.get('label', self.kind)} | "
                f"{cap} | RX=437.375MHz TX=435.313MHz"
            )
            return True

        if not self.tx_enabled:
            self._emit(
                f"[SDR-GS] RX-only radio ({self.radio_info.get('driver', self.kind)}) — TX uplink disabled."
            )
            return False

        if payload is None:
            self._emit(f"[SDR-GS] Ignored unsupported command for SDR TX: {text!r}")
            return False

        rf_pkt = encode_rf_packet(payload)
        with self._tx_lock:
            for attempt in range(2):
                if self._tx_sock is None:
                    try:
                        s = socket.create_connection((self.gr_host, self.tx_port), timeout=2.0)
                        s.settimeout(None)
                        self._tx_sock = s
                    except OSError as e:
                        self._emit(
                            f"!!! [SDR-TX ERROR] Cannot connect to {self.gr_host}:{self.tx_port}: {e}"
                        )
                        return False
                try:
                    self._tx_sock.sendall(rf_pkt)
                    self._emit(
                        f">>> [SDR-TX] {tag} ({len(payload)} B payload -> {len(rf_pkt)} B G3RUH/AX.25 sent)"
                    )
                    return True
                except OSError:
                    try:
                        self._tx_sock.close()
                    except Exception:
                        pass
                    self._tx_sock = None
                    if attempt == 1:
                        self._emit("!!! [SDR-TX ERROR] Failed to send RF packet to GNU Radio TX.")
        return False

    def close(self):
        self.running = False
        self.is_open = False
        for sock_attr in ("_tx_sock", "_rx_sock", "_cw_sock"):
            s = getattr(self, sock_attr, None)
            setattr(self, sock_attr, None)
            if s is not None:
                try:
                    s.close()
                except Exception:
                    pass
        for proc in self._procs:
            try:
                if proc.poll() is None:
                    proc.terminate()
            except Exception:
                pass
        for proc in self._procs:
            try:
                if proc.poll() is None:
                    proc.wait(timeout=2.0)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
        self._procs.clear()
