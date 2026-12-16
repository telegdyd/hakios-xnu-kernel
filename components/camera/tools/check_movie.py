"""Check a Camera.app MOV for decodable video and non-silent audio using ffmpeg."""

import argparse
import re
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("movie")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    args = parser.parse_args()
    result = subprocess.run([
        args.ffmpeg, "-nostdin", "-hide_banner", "-xerror", "-i", args.movie,
        "-map", "0:V:0", "-map", "0:a:0", "-af", "astats=reset=0",
        "-vf", "showinfo", "-vsync", "0",
        "-progress", "pipe:1", "-f", "null", "-"
    ], capture_output=True, text=True, errors="replace")
    if result.returncode:
        raise SystemExit(result.stderr.strip())
    frames = re.findall(r"^frame=\s*(\d+)", result.stdout, re.M)
    peaks = re.findall(r"Peak level dB: (\S+)", result.stderr)
    if not frames or int(frames[-1]) < 2:
        raise SystemExit("Fewer than two decoded video frames")
    if not peaks or not float(peaks[-1]) > -90:
        raise SystemExit("Audio missing or effectively silent (peak <= -90 dBFS)")
    times = [float(t) for t in re.findall(r"pts_time:\s*([-+.0-9eE]+)", result.stderr)]
    shape = re.search(r"\bs:(\d+x\d+)", result.stderr)
    if len(times) < 2 or any(b <= a for a, b in zip(times, times[1:])):
        raise SystemExit("Missing or non-increasing video timestamps")
    fps = (len(times) - 1) / (times[-1] - times[0])
    gap = max(b - a for a, b in zip(times, times[1:]))
    print(f"{shape[1] if shape else 'Unknown size'}, {fps:.2f} fps, longest gap {gap:.3f} s")
    print(f"{frames[-1]} decoded video frames, audio peak {peaks[-1]} dBFS")
    print("Listen for the test tone and check sync during playback.")


if __name__ == "__main__":
    main()
