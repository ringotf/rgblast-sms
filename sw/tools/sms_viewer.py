#!/usr/bin/env python3
# RGBlast SMS packed-FB viewer (lossless RGB222).
# Needs Python 3.6+ (not Python 2).
#
# Protocol matches sw/fb_dump.c (request/response — reliable):
#   Host -> device:  newline (or F)
#   Device -> host:  20-byte header + packed payload
#
# pip install pyserial pygame pillow
#
#   py -3 sms_viewer.py COM18
#   py -3 sms_viewer.py COM18 --once

import argparse
import struct
import sys
import time

if sys.version_info[0] < 3 or sys.version_info[:2] < (3, 6):
    sys.stderr.write(
        "sms_viewer.py needs Python 3.6+.\n"
        "You ran: {} {}\n"
        "Try:  py -3 sms_viewer.py COM18\n"
        "  or: python3 sms_viewer.py COM18\n".format(sys.executable, sys.version)
    )
    sys.exit(1)

import serial
from serial.tools import list_ports
from PIL import Image

try:
    import pygame
except ImportError:
    pygame = None

MAGIC = 0x36424752  # 'RGB6' little-endian
HEADER_FMT = "<IHHHHHHI"  # magic, w, h, stride, y_skip, bpp, pack, payload_len
HEADER_SIZE = struct.calcsize(HEADER_FMT)

RECONNECT_INTERVAL_S = 0.5


def print_ports():
    ports = list(list_ports.comports())
    if not ports:
        print("No serial ports found. Is the Pico plugged in / driver installed?")
        return
    print("Available serial ports:")
    for p in ports:
        print("  {:10}  {}".format(p.device, p.description))
        if p.hwid:
            print("             {}".format(p.hwid))
    print("Pick the RGBlast / Pico CDC port (not a Bluetooth COM).")


def port_present(port_name):
    want = port_name.upper()
    for p in list_ports.comports():
        if p.device.upper() == want:
            return True
    return False


def is_disconnect_error(exc):
    if isinstance(exc, serial.SerialException):
        return True
    if isinstance(exc, (OSError, PermissionError, IOError)):
        return True
    msg = str(exc).lower()
    needles = (
        "permissionerror",
        "writefile failed",
        "clearcommerror failed",
        "device does not recognize",
        "the device does not recognize",
        "the system cannot find",
        "access is denied",
        "file not found",
        "handle is invalid",
        "device attached to the system is not functioning",
    )
    for n in needles:
        if n in msg:
            return True
    return False


def safe_close(ser):
    if ser is None:
        return None
    try:
        if getattr(ser, "is_open", False):
            ser.close()
    except Exception:
        pass
    return None


def open_serial(port, baud, settle_s=0.4):
    ser = serial.Serial(port, baud, timeout=0.2)
    time.sleep(settle_s)
    try:
        ser.reset_input_buffer()
        ser.reset_output_buffer()
    except Exception:
        pass
    return ser


def expand2(v):
    return v * 85


def unpack_rgb6(payload, width, height, stride, pack=5):
    if pack != 5:
        raise ValueError("unsupported pack {}".format(pack))
    if stride % pack != 0:
        raise ValueError("stride {} not divisible by pack {}".format(stride, pack))

    words_per_line = stride // pack
    need = height * words_per_line * 4
    if len(payload) < need:
        raise ValueError("payload short: got {} need {}".format(len(payload), need))

    out = bytearray(width * height * 3)
    oi = 0
    for row in range(height):
        base = row * words_per_line * 4
        col = 0
        for w in range(words_per_line):
            word = struct.unpack_from("<I", payload, base + w * 4)[0]
            for phase in range(pack):
                if col >= width:
                    break
                pix = (word >> (24 - phase * 6)) & 0x3F
                r = expand2((pix >> 4) & 3)
                g = expand2((pix >> 2) & 3)
                b = expand2(pix & 3)
                out[oi] = r
                out[oi + 1] = g
                out[oi + 2] = b
                oi += 3
                col += 1
    return bytes(out)


def read_exact(ser, n, timeout_s=5.0):
    deadline = time.time() + timeout_s
    buf = bytearray()
    while len(buf) < n:
        if time.time() > deadline:
            raise TimeoutError("timeout reading {} bytes (got {})".format(n, len(buf)))
        try:
            chunk = ser.read(n - len(buf))
        except Exception as e:
            if is_disconnect_error(e):
                raise serial.SerialException("disconnected during read: {}".format(e))
            raise
        if chunk:
            buf.extend(chunk)
    return bytes(buf)


def sync_header(ser, timeout_s=5.0):
    deadline = time.time() + timeout_s
    window = bytearray()
    magic_le = struct.pack("<I", MAGIC)

    while time.time() < deadline:
        try:
            b = ser.read(1)
        except Exception as e:
            if is_disconnect_error(e):
                raise serial.SerialException("disconnected during sync: {}".format(e))
            raise
        if not b:
            continue
        window += b
        if len(window) > 256:
            window = window[-256:]
        idx = window.find(magic_le)
        if idx < 0:
            continue
        after = window[idx + 4 :]
        rest_need = HEADER_SIZE - 4
        rest = after + read_exact(ser, rest_need - len(after), timeout_s=timeout_s)
        raw = magic_le + rest[:rest_need]
        magic, w, h, stride, y_skip, bpp, pack, payload_len = struct.unpack(HEADER_FMT, raw)
        if magic != MAGIC:
            continue
        return {
            "width": w,
            "height": h,
            "stride": stride,
            "y_skip": y_skip,
            "bpp": bpp,
            "pack": pack,
            "payload_len": payload_len,
        }
    raise TimeoutError("no RGB6 header found (is firmware dumping? wrong COM port?)")


def grab_frame(ser):
    """Request one full frame (reliable path)."""
    try:
        ser.reset_input_buffer()
        ser.write(b"\n")
        ser.flush()
    except Exception as e:
        if is_disconnect_error(e):
            raise serial.SerialException("disconnected during write: {}".format(e))
        raise
    hdr = sync_header(ser, timeout_s=5.0)
    payload = read_exact(ser, hdr["payload_len"], timeout_s=8.0)
    return hdr, payload


def pump_pygame_events():
    if pygame is None:
        return True, False
    save = False
    for event in pygame.event.get():
        if event.type == pygame.QUIT:
            return False, False
        if event.type == pygame.KEYDOWN:
            if event.key == pygame.K_ESCAPE:
                return False, False
            if event.key == pygame.K_s:
                save = True
    return True, save


def reconnect_loop(port, baud, screen, font):
    print("Disconnected. Waiting for {} to return...".format(port))
    next_try = 0.0
    while True:
        running, _save = pump_pygame_events()
        if not running:
            return None, False
        if screen is not None and font is not None:
            screen.fill((20, 20, 24))
            screen.blit(font.render("Disconnected — replug board", True, (255, 180, 60)), (8, 8))
            screen.blit(
                font.render("Retrying {} ...  (Esc to quit)".format(port), True, (180, 180, 180)),
                (8, 32),
            )
            pygame.display.flip()

        now = time.time()
        if now >= next_try:
            next_try = now + RECONNECT_INTERVAL_S
            if port_present(port):
                try:
                    ser = open_serial(port, baud, settle_s=0.5)
                    print("Reconnected on {}.".format(port))
                    return ser, True
                except serial.SerialException:
                    pass
                except Exception:
                    pass
        time.sleep(0.05)


def main():
    ap = argparse.ArgumentParser(description="RGBlast SMS packed-FB viewer")
    ap.add_argument(
        "port",
        nargs="?",
        default=None,
        help="Serial port (e.g. COM18). Omit with --list to show ports.",
    )
    ap.add_argument("--list", action="store_true", help="List serial ports and exit")
    ap.add_argument("--baud", type=int, default=115200, help="Baud (USB CDC ignores rate)")
    ap.add_argument("--once", action="store_true", help="Grab one frame, save PNG, exit")
    ap.add_argument(
        "--save",
        default="frame.png",
        help="PNG path for --once or when pressing S (default frame.png)",
    )
    ap.add_argument(
        "--record",
        action="store_true",
        help="Save every frame to --save (default: only save on S key)",
    )
    ap.add_argument("--no-display", action="store_true", help="Do not open pygame window")
    args = ap.parse_args()

    print("(Python {} from {})".format(sys.version.split()[0], sys.executable))

    if args.list or not args.port:
        print_ports()
        if not args.port:
            print("\nUsage: py -3 sms_viewer.py COMx")
            return 0 if args.list else 1
        if args.list:
            return 0

    try:
        ser = open_serial(args.port, args.baud)
    except serial.SerialException as e:
        sys.stderr.write("Could not open port {!r}: {}\n\n".format(args.port, e))
        print_ports()
        sys.stderr.write(
            "\nTips:\n"
            "  - Flash RGBLAST_SMS_PAL.uf2 and unplug/replug USB\n"
            "  - Close other apps using the port (PuTTY, Arduino serial, VS Code serial)\n"
            "  - Device Manager -> Ports (COM & LPT) for the real COMx number\n"
        )
        return 1

    print("Opened {}. Request/response mode (newline per frame).".format(args.port))
    print("Unplug/replug is OK — viewer will reconnect automatically.")

    if args.once or args.no_display or pygame is None:
        if pygame is None and not args.once and not args.no_display:
            sys.stderr.write("pygame not installed; use --once or: pip install pygame\n")
        try:
            hdr, payload = grab_frame(ser)
            rgb = unpack_rgb6(payload, hdr["width"], hdr["height"], hdr["stride"], hdr["pack"])
            img = Image.frombytes("RGB", (hdr["width"], hdr["height"]), rgb)
            img.save(args.save)
            print(
                "Saved {} {}x{} stride={} y_skip={} payload={}".format(
                    args.save,
                    hdr["width"],
                    hdr["height"],
                    hdr["stride"],
                    hdr["y_skip"],
                    hdr["payload_len"],
                )
            )
        finally:
            safe_close(ser)
        return 0

    print("Keys: S = save PNG  |  Esc = quit" + ("  |  --record on" if args.record else ""))

    pygame.init()
    screen = None
    font = pygame.font.SysFont("Consolas", 18, True)
    frame_count = 0
    running = True
    w = h = 320
    last_err_print = 0.0
    fps_times = []
    fps_display = 0.0
    last_frame_t = None
    last_rgb = None
    last_size = None
    status_msg = ""
    status_until = 0.0

    while running:
        running, save_key = pump_pygame_events()
        if not running:
            break

        if save_key and last_rgb is not None and last_size is not None:
            try:
                Image.frombytes("RGB", last_size, last_rgb).save(args.save)
                status_msg = "Saved {}".format(args.save)
                status_until = time.time() + 1.5
                print(status_msg)
            except Exception as e:
                sys.stderr.write("save failed: {}\n".format(e))

        try:
            hdr, payload = grab_frame(ser)
            rgb = unpack_rgb6(payload, hdr["width"], hdr["height"], hdr["stride"], hdr["pack"])
            w, h = hdr["width"], hdr["height"]
            last_rgb = rgb
            last_size = (w, h)

            if args.record:
                Image.frombytes("RGB", (w, h), rgb).save(args.save)

            frame_count += 1

            now = time.time()
            fps_times.append(now)
            cutoff = now - 1.0
            while fps_times and fps_times[0] < cutoff:
                fps_times.pop(0)
            if len(fps_times) >= 2:
                span = fps_times[-1] - fps_times[0]
                if span > 0:
                    fps_display = (len(fps_times) - 1) / span
            elif last_frame_t is not None and now > last_frame_t:
                fps_display = 1.0 / (now - last_frame_t)
            last_frame_t = now

            if screen is None or screen.get_size() != (w, h):
                screen = pygame.display.set_mode((w, h), pygame.RESIZABLE)
                pygame.display.set_caption("RGBlast SMS Viewer")

            surf = pygame.image.frombuffer(rgb, (w, h), "RGB")
            screen.blit(surf, (0, 0))
            label = font.render(
                "{}  {}x{}  {:.1f} fps".format(frame_count, w, h, fps_display),
                True,
                (255, 40, 40),
            )
            screen.blit(label, (4, 4))
            if now < status_until and status_msg:
                screen.blit(font.render(status_msg, True, (80, 255, 120)), (4, 24))
            pygame.display.set_caption(
                "RGBlast SMS Viewer — {:.1f} fps".format(fps_display)
            )
            pygame.display.flip()

        except Exception as e:
            if is_disconnect_error(e) or not port_present(args.port):
                ser = safe_close(ser)
                fps_times = []
                last_frame_t = None
                fps_display = 0.0
                if screen is None:
                    screen = pygame.display.set_mode((max(w, 320), max(h, 120)), pygame.RESIZABLE)
                    pygame.display.set_caption("RGBlast SMS Viewer")
                ser, ok = reconnect_loop(args.port, args.baud, screen, font)
                if not ok:
                    running = False
                continue

            now = time.time()
            if now - last_err_print > 1.0:
                sys.stderr.write("frame error: {}\n".format(e))
                last_err_print = now
            time.sleep(0.15)

    safe_close(ser)
    pygame.quit()
    return 0


if __name__ == "__main__":
    sys.exit(main())
