#!/usr/bin/env python3
# RGBlast SMS packed-FB viewer (lossless RGB222).
# Needs Python 3.6+ (not Python 2).
#
# Protocol matches sw/fb_dump.c (request/response only):
#   Host -> device:  newline (or F)
#   Device -> host:  20-byte RGB6 header + packed payload (border-cropped)
# Header width/height/stride describe the dump region; DVI still uses full FB.
#
# pip install pyserial pygame pillow
#
#   py -3 sms_viewer.py COM18
#   py -3 sms_viewer.py COM18 --scale 4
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
    """True only for a really dead link — NOT timeouts (those are soft).

    Note: TimeoutError subclasses OSError in Python 3, so we must exclude it
    or every 'no RGB6 header' soft miss becomes a reconnect storm.
    """
    if isinstance(exc, TimeoutError):
        return False
    # Write/read timeouts while the COM port still exists
    try:
        if isinstance(exc, serial.SerialTimeoutException):
            return False
    except AttributeError:
        pass
    if isinstance(exc, serial.SerialException):
        msg = str(exc).lower()
        # Timeouts re-wrapped as SerialException
        if "timeout" in msg:
            return False
        return True
    if isinstance(exc, (PermissionError,)):
        return True
    if isinstance(exc, OSError):
        msg = str(exc).lower()
        if "timeout" in msg:
            return False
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


def drain_input(ser, max_bytes=256 * 1024, max_s=0.3):
    """Read and discard pending IN data so OUT writes are not deadlocked."""
    if ser is None:
        return
    deadline = time.time() + max_s
    got = 0
    try:
        while got < max_bytes and time.time() < deadline:
            n = ser.in_waiting
            if n <= 0:
                break
            chunk = ser.read(min(n, 8192))
            if not chunk:
                break
            got += len(chunk)
    except Exception:
        pass
    try:
        ser.reset_input_buffer()
    except Exception:
        pass


def open_serial(port, baud, settle_s=1.0):
    """Open CDC for the Pico dump path.

    DTR is set high after open: TinyUSB's tud_cdc_connected() needs it, and a
    normal Pico does not reset on DTR (only 1200-baud / vendor reset IF).
    Firmware dump also accepts the link via tud_ready() so it works either way.
    """
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.25
    # None = blocking write (control bytes are tiny).
    ser.write_timeout = None
    ser.dsrdtr = False
    ser.rtscts = False
    ser.xonxoff = False
    ser.open()
    try:
        ser.dtr = True
        ser.rts = True
    except Exception:
        pass
    try:
        ser.set_buffer_size(rx_size=1024 * 1024, tx_size=16 * 1024)
    except Exception:
        pass
    time.sleep(settle_s)
    drain_input(ser)
    return ser


def expand2(v):
    """Map 2-bit SMS channel 0..3 → 8-bit 0,85,170,255."""
    return v * 85


# SMS RGB222 = 64 colours. Precompute RGB888 triples once.
# Index = 6-bit pix (R2<<4)|(G2<<2)|B2; value = (r, g, b) bytes.
_RGB222_LUT = tuple(
    (expand2((pix >> 4) & 3), expand2((pix >> 2) & 3), expand2(pix & 3))
    for pix in range(64)
)


def unpack_rgb6(payload, width, height, stride, pack=5):
    """Unpack packed 6bpp dump to RGB888 using a 64-entry RGB222 LUT.

    stride is pixels per payload line (pack-aligned, may be > width when the
    last word has padding). Payload is tightly packed dump rows only.
    """
    if pack != 5:
        raise ValueError("unsupported pack {}".format(pack))
    if stride % pack != 0:
        raise ValueError("stride {} not divisible by pack {}".format(stride, pack))
    if width > stride:
        raise ValueError("width {} > stride {}".format(width, stride))

    words_per_line = stride // pack
    need = height * words_per_line * 4
    if len(payload) < need:
        raise ValueError("payload short: got {} need {}".format(len(payload), need))

    lut = _RGB222_LUT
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
                r, g, b = lut[(word >> (24 - phase * 6)) & 0x3F]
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


# Bytes already pulled from CDC but not yet consumed as a frame.
_stream_carry = bytearray()


def clear_stream_carry():
    global _stream_carry
    _stream_carry = bytearray()


def stream_available(ser):
    try:
        waiting = ser.in_waiting
    except Exception:
        waiting = 0
    return len(_stream_carry) + int(waiting)


def stream_read(ser, n, timeout_s=5.0):
    """Read n bytes from carry + serial. Does not magic-scan."""
    global _stream_carry
    if n <= 0:
        return b""
    if len(_stream_carry) >= n:
        out = bytes(_stream_carry[:n])
        del _stream_carry[:n]
        return out
    need = n - len(_stream_carry)
    out = bytearray(_stream_carry)
    _stream_carry = bytearray()
    out.extend(read_exact(ser, need, timeout_s=timeout_s))
    return bytes(out)


def stream_discard(ser, n, timeout_s=5.0):
    """Drop n bytes from the stream (complete frames we are skipping)."""
    global _stream_carry
    if n <= 0:
        return
    if len(_stream_carry) >= n:
        del _stream_carry[:n]
        return
    n -= len(_stream_carry)
    _stream_carry = bytearray()
    # Discard in chunks from the port.
    deadline = time.time() + timeout_s
    while n > 0:
        if time.time() > deadline:
            raise TimeoutError("timeout discarding {} bytes".format(n))
        chunk = ser.read(min(n, 8192))
        if not chunk:
            continue
        n -= len(chunk)


def header_plausible(w, h, stride, y_skip, bpp, pack, payload_len):
    """Reject false RGB6 hits inside payload noise."""
    if bpp != 6 or pack != 5:
        return False
    if w < 16 or h < 16 or w > 400 or h > 300:
        return False
    if stride < w or stride > 400 or (stride % pack) != 0:
        return False
    if y_skip > 512:
        return False
    expect = h * (stride // pack) * 4
    if payload_len != expect:
        return False
    if payload_len > 200000:
        return False
    return True


def parse_header(raw):
    if len(raw) < HEADER_SIZE:
        return None
    magic, w, h, stride, y_skip, bpp, pack, payload_len = struct.unpack(
        HEADER_FMT, raw[:HEADER_SIZE]
    )
    if magic != MAGIC:
        return None
    if not header_plausible(w, h, stride, y_skip, bpp, pack, payload_len):
        return None
    return {
        "width": w,
        "height": h,
        "stride": stride,
        "y_skip": y_skip,
        "bpp": bpp,
        "pack": pack,
        "payload_len": payload_len,
    }


def sync_header(ser, timeout_s=5.0):
    """Scan CDC for a valid RGB6 header (only used to lock onto the stream)."""
    global _stream_carry
    deadline = time.time() + timeout_s
    window = bytearray(_stream_carry)
    _stream_carry = bytearray()
    magic_le = struct.pack("<I", MAGIC)

    while time.time() < deadline:
        if len(window) < HEADER_SIZE:
            try:
                waiting = ser.in_waiting
            except Exception:
                waiting = 0
            to_read = waiting if waiting > 0 else 64
            if to_read > 4096:
                to_read = 4096
            try:
                chunk = ser.read(to_read)
            except Exception as e:
                if is_disconnect_error(e):
                    raise serial.SerialException("disconnected during sync: {}".format(e))
                raise
            if chunk:
                window += chunk
            elif not window:
                continue

        start = 0
        wait_more = False
        while True:
            idx = window.find(magic_le, start)
            if idx < 0:
                if len(window) > 3:
                    window = window[-3:]
                break
            if len(window) < idx + HEADER_SIZE:
                window = window[idx:]
                wait_more = True
                break
            raw = bytes(window[idx : idx + HEADER_SIZE])
            hdr = parse_header(raw)
            if hdr is None:
                start = idx + 1
                continue
            # Keep everything after the header as stream carry (start of payload).
            _stream_carry = bytearray(window[idx + HEADER_SIZE :])
            return hdr
        if wait_more:
            continue
    _stream_carry = window
    raise TimeoutError("no RGB6 header found (is firmware dumping? wrong COM port?)")


def grab_frame(ser):
    """Request one full frame (newline → RGB6 header + payload)."""
    clear_stream_carry()
    try:
        drain_input(ser, max_s=0.15)
        ser.write(b"\n")
        ser.flush()
    except Exception as e:
        if is_disconnect_error(e):
            raise serial.SerialException("disconnected during write: {}".format(e))
        raise
    hdr = sync_header(ser, timeout_s=5.0)
    need = hdr["payload_len"]
    payload = stream_read(ser, need, timeout_s=8.0)
    clear_stream_carry()
    return hdr, payload


def pump_pygame_events():
    """Returns (running, save_requested, scale_set_or_None)."""
    if pygame is None:
        return True, False, None
    save = False
    scale_set = None
    for event in pygame.event.get():
        if event.type == pygame.QUIT:
            return False, False, None
        if event.type == pygame.KEYDOWN:
            if event.key == pygame.K_ESCAPE:
                return False, False, None
            if event.key == pygame.K_s:
                save = True
            # Integer zoom: 1–4 keys (nearest-neighbor stretch; host-only).
            if event.key == pygame.K_1:
                scale_set = 1
            elif event.key == pygame.K_2:
                scale_set = 2
            elif event.key == pygame.K_3:
                scale_set = 3
            elif event.key == pygame.K_4:
                scale_set = 4
    return True, save, scale_set


def reconnect_loop(port, baud, screen, font):
    print("Disconnected. Waiting for {} to return...".format(port))
    next_try = 0.0
    while True:
        running, _save, _scale = pump_pygame_events()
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
    ap.add_argument(
        "--scale",
        type=int,
        default=2,
        choices=(1, 2, 3, 4),
        help="Window integer scale (nearest-neighbor). Default 2. Keys 1-4 live.",
    )
    ap.add_argument("--no-display", action="store_true", help="Do not open pygame window")
    args = ap.parse_args()
    scale = int(args.scale)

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

    print("Opened {}. Request mode (newline per frame).".format(args.port))
    print("Unplug/replug is OK — viewer will reconnect automatically.")
    print("Waiting for first frame...")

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

    print(
        "Keys: S = save  |  1-4 = scale  |  Esc = quit"
        + ("  |  --record on" if args.record else "")
        + "  |  scale={}x".format(scale)
    )

    pygame.init()
    # Placeholder window so it is obvious the app is running while syncing.
    screen = pygame.display.set_mode((320 * scale, 120 * scale), pygame.RESIZABLE)
    pygame.display.set_caption("RGBlast SMS Viewer — waiting for frame...")
    font = pygame.font.SysFont("Consolas", 18, True)
    screen.fill((20, 20, 24))
    screen.blit(font.render("Waiting for RGB6 frame from device...", True, (255, 200, 80)), (8, 8))
    screen.blit(
        font.render("{}  [request]  scale {}x".format(args.port, scale), True, (180, 180, 180)),
        (8, 32),
    )
    pygame.display.flip()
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

    try:
        while running:
            running, save_key, scale_set = pump_pygame_events()
            if not running:
                break
            if scale_set is not None and scale_set != scale:
                scale = scale_set
                status_msg = "Scale {}x".format(scale)
                status_until = time.time() + 1.2
                print(status_msg)
                # Resize immediately if we already have a frame size.
                if last_size is not None:
                    dw, dh = last_size[0] * scale, last_size[1] * scale
                    screen = pygame.display.set_mode((dw, dh), pygame.RESIZABLE)

            if save_key and last_rgb is not None and last_size is not None:
                try:
                    # Always save native (unscaled) pixels.
                    Image.frombytes("RGB", last_size, last_rgb).save(args.save)
                    status_msg = "Saved {} (native {}x{})".format(
                        args.save, last_size[0], last_size[1]
                    )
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

                # Display size only — unpack stays native (no USB/CPU impact).
                dw, dh = w * scale, h * scale
                if screen is None or screen.get_size() != (dw, dh):
                    screen = pygame.display.set_mode((dw, dh), pygame.RESIZABLE)

                # frombuffer is zero-copy; scale is nearest-neighbor (crisp pixels).
                surf = pygame.image.frombuffer(rgb, (w, h), "RGB")
                if scale == 1:
                    screen.blit(surf, (0, 0))
                else:
                    screen.blit(pygame.transform.scale(surf, (dw, dh)), (0, 0))

                label = font.render(
                    "{}  {}x{}  {:.1f} fps  {}x".format(
                        frame_count, w, h, fps_display, scale
                    ),
                    True,
                    (255, 40, 40),
                )
                screen.blit(label, (4, 4))
                if now < status_until and status_msg:
                    screen.blit(font.render(status_msg, True, (80, 255, 120)), (4, 24))
                pygame.display.set_caption(
                    "RGBlast SMS Viewer — {:.1f} fps — {}x".format(fps_display, scale)
                )
                pygame.display.flip()

            except Exception as e:
                # Timeouts / sync misses are NOT disconnects — do not close the port
                # (re-open can DTR-reset the Pico and cause a reconnect storm).
                hard = is_disconnect_error(e)
                gone = not port_present(args.port)
                if hard or gone:
                    sys.stderr.write(
                        "link lost ({}): {}\n".format(
                            "port gone" if gone else "serial error", e
                        )
                    )
                    ser = safe_close(ser)
                    fps_times = []
                    last_frame_t = None
                    fps_display = 0.0
                    clear_stream_carry()
                    if screen is None:
                        screen = pygame.display.set_mode(
                            (max(w, 320), max(h, 120)), pygame.RESIZABLE
                        )
                        pygame.display.set_caption("RGBlast SMS Viewer")
                    ser, ok = reconnect_loop(args.port, args.baud, screen, font)
                    if not ok:
                        running = False
                    elif ser is not None:
                        time.sleep(0.8)  # let USB re-enum finish
                    continue

                now = time.time()
                if now - last_err_print > 1.0:
                    sys.stderr.write("frame error: {} ({})\n".format(e, type(e).__name__))
                    last_err_print = now
                clear_stream_carry()
                time.sleep(0.05)
    finally:
        safe_close(ser)
        pygame.quit()
    return 0


if __name__ == "__main__":
    sys.exit(main())
