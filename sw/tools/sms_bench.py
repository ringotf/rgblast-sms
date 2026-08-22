#!/usr/bin/env python3
# Receive-only (and optional unpack) FPS bench for RGBlast SMS CDC dump.
# Request/response only (newline per frame).
#
#   py -3 sms_bench.py COM18
#   py -3 sms_bench.py COM18 --seconds 10
#   py -3 sms_bench.py COM18 --unpack
#   py -3 sms_bench.py COM18 --unpack --display

from __future__ import print_function

import argparse
import os
import sys
import time

if sys.version_info[0] < 3 or sys.version_info[:2] < (3, 6):
    sys.stderr.write("sms_bench.py needs Python 3.6+.\n")
    sys.exit(1)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import sms_viewer as sv


def percentile(sorted_vals, p):
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return float(sorted_vals[0])
    k = (len(sorted_vals) - 1) * (p / 100.0)
    f = int(k)
    c = min(f + 1, len(sorted_vals) - 1)
    if f == c:
        return float(sorted_vals[f])
    return float(sorted_vals[f] + (sorted_vals[c] - sorted_vals[f]) * (k - f))


def main():
    ap = argparse.ArgumentParser(
        description="RGBlast SMS CDC dump bench (request/response)"
    )
    ap.add_argument("port", nargs="?", default=None, help="Serial port (e.g. COM18)")
    ap.add_argument("--list", action="store_true", help="List serial ports and exit")
    ap.add_argument("--baud", type=int, default=115200, help="Baud (USB CDC ignores rate)")
    ap.add_argument(
        "--seconds",
        type=float,
        default=8.0,
        help="How long to run (default 8)",
    )
    ap.add_argument(
        "--frames",
        type=int,
        default=0,
        help="Stop after N frames (0 = use --seconds only)",
    )
    ap.add_argument(
        "--unpack",
        action="store_true",
        help="Also unpack each frame with the 64-entry RGB222 LUT (CPU cost)",
    )
    ap.add_argument(
        "--display",
        action="store_true",
        help="Unpack + pygame blit each frame (full viewer-ish cost)",
    )
    ap.add_argument(
        "--warmup",
        type=int,
        default=2,
        help="Frames to skip before timing (default 2)",
    )
    args = ap.parse_args()

    print("(Python {} from {})".format(sys.version.split()[0], sys.executable))

    if args.list or not args.port:
        sv.print_ports()
        if not args.port:
            print("\nUsage: py -3 sms_bench.py COMx")
            return 0 if args.list else 1
        return 0

    if args.display:
        args.unpack = True
        if sv.pygame is None:
            sys.stderr.write("pygame required for --display: pip install pygame\n")
            return 1
        sv.pygame.init()
        screen = None
        font = sv.pygame.font.SysFont("Consolas", 16, True)
    else:
        screen = None
        font = None

    try:
        ser = sv.open_serial(args.port, args.baud)
    except sv.serial.SerialException as e:
        sys.stderr.write("Could not open port {!r}: {}\n\n".format(args.port, e))
        sv.print_ports()
        return 1

    mode = "receive-only"
    if args.display:
        mode = "receive + unpack(LUT) + display"
    elif args.unpack:
        mode = "receive + unpack(LUT)"

    print("Opened {}.".format(args.port))
    print("Mode: {}".format(mode))
    print("Protocol: request (newline per frame).")
    print("Running ~{:.1f}s{} ... Ctrl+C to stop early.\n".format(
        args.seconds,
        " or {} frames".format(args.frames) if args.frames else "",
    ))

    wire_ms = []
    unpack_ms = []
    total_ms = []
    bytes_ok = 0
    frames_ok = 0
    frames_fail = 0
    last_hdr = None
    t_end = time.time() + args.seconds
    t0_run = None

    try:
        while True:
            if args.frames and frames_ok >= args.frames:
                break
            if frames_ok >= args.warmup and time.time() >= t_end:
                break

            t0 = time.perf_counter()
            try:
                hdr, payload = sv.grab_frame(ser)
            except Exception as e:
                frames_fail += 1
                if sv.is_disconnect_error(e):
                    sys.stderr.write("disconnected: {}\n".format(e))
                    break
                sys.stderr.write("frame error: {}\n".format(e))
                sv.clear_stream_carry()
                time.sleep(0.05)
                continue

            t_wire = time.perf_counter()
            wire_dt = (t_wire - t0) * 1000.0

            unpack_dt = 0.0
            rgb = None
            if args.unpack:
                rgb = sv.unpack_rgb6(
                    payload,
                    hdr["width"],
                    hdr["height"],
                    hdr["stride"],
                    hdr["pack"],
                )
                unpack_dt = (time.perf_counter() - t_wire) * 1000.0

            if args.display and rgb is not None:
                w, h = hdr["width"], hdr["height"]
                if screen is None or screen.get_size() != (w, h):
                    screen = sv.pygame.display.set_mode((w, h))
                    sv.pygame.display.set_caption("sms_bench")
                surf = sv.pygame.image.frombuffer(rgb, (w, h), "RGB")
                screen.blit(surf, (0, 0))
                if font is not None:
                    screen.blit(
                        font.render(
                            "bench  #{}  wire {:.1f}ms".format(frames_ok + 1, wire_dt),
                            True,
                            (255, 40, 40),
                        ),
                        (4, 4),
                    )
                sv.pygame.display.flip()
                for event in sv.pygame.event.get():
                    if event.type == sv.pygame.QUIT:
                        raise KeyboardInterrupt
                    if event.type == sv.pygame.KEYDOWN and event.key == sv.pygame.K_ESCAPE:
                        raise KeyboardInterrupt

            total_dt = (time.perf_counter() - t0) * 1000.0
            last_hdr = hdr
            n = 20 + hdr["payload_len"]

            if frames_ok >= args.warmup:
                if t0_run is None:
                    t0_run = time.perf_counter()
                wire_ms.append(wire_dt)
                if args.unpack:
                    unpack_ms.append(unpack_dt)
                total_ms.append(total_dt)
                bytes_ok += n

            frames_ok += 1
            if (frames_ok % 10) == 0:
                print(
                    "  ... {} frames  last wire={:.1f} ms  payload={} B".format(
                        frames_ok, wire_dt, hdr["payload_len"]
                    )
                )
    except KeyboardInterrupt:
        print("\n(stopped)")
    finally:
        sv.safe_close(ser)
        if args.display and sv.pygame is not None:
            sv.pygame.quit()

    timed = len(total_ms)
    if timed < 1:
        print("No timed frames (need more than --warmup {}). fails={}".format(
            args.warmup, frames_fail
        ))
        return 1

    elapsed = time.perf_counter() - t0_run if t0_run else 0.0
    if elapsed <= 0:
        elapsed = sum(total_ms) / 1000.0

    fps = timed / elapsed
    mib_s = (bytes_ok / (1024.0 * 1024.0)) / elapsed

    wire_s = sorted(wire_ms)
    total_s = sorted(total_ms)

    print("========== results ==========")
    print("mode:          {}".format(mode))
    if last_hdr:
        print(
            "frame:         {}x{} stride={} pack={} payload={} B (+20 hdr)".format(
                last_hdr["width"],
                last_hdr["height"],
                last_hdr["stride"],
                last_hdr["pack"],
                last_hdr["payload_len"],
            )
        )
    print("timed frames:  {}  (warmup skipped: {}, fails: {})".format(
        timed, min(args.warmup, frames_ok), frames_fail
    ))
    print("elapsed:       {:.3f} s".format(elapsed))
    print("FPS:           {:.2f}".format(fps))
    print("throughput:    {:.3f} MiB/s  ({:.1f} KB/s)".format(
        mib_s, (bytes_ok / 1024.0) / elapsed
    ))
    print(
        "wire ms:       min={:.1f}  avg={:.1f}  p50={:.1f}  p95={:.1f}  max={:.1f}".format(
            wire_s[0],
            sum(wire_s) / len(wire_s),
            percentile(wire_s, 50),
            percentile(wire_s, 95),
            wire_s[-1],
        )
    )
    if unpack_ms:
        u = sorted(unpack_ms)
        print(
            "unpack ms:     min={:.1f}  avg={:.1f}  p50={:.1f}  p95={:.1f}  max={:.1f}".format(
                u[0],
                sum(u) / len(u),
                percentile(u, 50),
                percentile(u, 95),
                u[-1],
            )
        )
    print(
        "total ms:      min={:.1f}  avg={:.1f}  p50={:.1f}  p95={:.1f}  max={:.1f}".format(
            total_s[0],
            sum(total_s) / len(total_s),
            percentile(total_s, 50),
            percentile(total_s, 95),
            total_s[-1],
        )
    )
    print("==============================")
    return 0


if __name__ == "__main__":
    sys.exit(main())
