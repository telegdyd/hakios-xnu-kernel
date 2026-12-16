#!/usr/bin/env python3
"""
Refresh the Apple Store session via ipatool v2.8.1 (in WSL) and sync the
local keyring + store_session.json + ACAccount to the phone so on-device
App Store downloads work standalone without a PC relay.
"""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

WORKSPACE = Path(__file__).resolve().parents[4]
SWEET_SH = WORKSPACE / "hakios" / "devices" / "negroni" / "tools" / "sweet-sh.py"


def run_sweet(*args: str, check: bool = True) -> str:
    env = os.environ.copy()
    env["SWEETD_HOST"] = env.get("SWEETD_HOST", "192.168.7.2")
    proc = subprocess.run(
        [sys.executable, str(SWEET_SH), *args],
        env=env,
        capture_output=True,
        text=True,
    )
    if check and proc.returncode != 0:
        print(proc.stdout)
        print(proc.stderr, file=sys.stderr)
        raise RuntimeError(f"sweet-sh.py {' '.join(args)} failed (rc={proc.returncode})")
    return proc.stdout


def wsl_copy_to_phone(wsl_path: str, phone_path: str, mode: str = "600") -> None:
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        win_tmp = Path(tf.name)
    try:
        wsl_tmp = "/mnt/" + win_tmp.drive[0].lower() + win_tmp.as_posix()[2:]
        subprocess.check_call(["wsl", "-d", "Debian", "--", "cp", wsl_path, wsl_tmp])
        run_sweet("rm", phone_path, check=False)
        run_sweet("--put", str(win_tmp), phone_path, mode)
    finally:
        win_tmp.unlink(missing_ok=True)


def main() -> int:
    email = input("Apple Account email: ").strip()
    if not email:
        print("Email is required.")
        return 1

    print("[1/4] Signing in with ipatool v2.8.1 (enter password & 2FA when prompted)...")
    rc = subprocess.call(
        [
            "wsl", "-d", "Debian", "--",
            "/home/teleg/hakios-build/ipatool", "auth", "login",
            "-e", email,
            "--keychain-passphrase", "hakios",
        ]
    )
    if rc != 0:
        print(f"[ipatool] auth login exited with code {rc}")
        return rc

    print("[2/4] Extracting refreshed session + cookies + GUID...")
    with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as tf:
        win_tmp = Path(tf.name)
    wsl_tmp = "/mnt/" + win_tmp.drive[0].lower() + win_tmp.as_posix()[2:]
    try:
        subprocess.check_call(["wsl", "-d", "Debian", "--", "/home/teleg/hakios-build/ipatool-dump", wsl_tmp])
        d = json.loads(win_tmp.read_text(encoding="utf-8"))
        base_sf = d.get("storefront", "143441-1,34").split(",")[0]
        d["storefront"] = base_sf + ",29"
        d["storefront_download"] = base_sf + ",34"
        mac = subprocess.check_output(
            ["wsl", "-d", "Debian", "bash", "-c", "cat /sys/class/net/eth0/address | tr -d ':' | tr 'a-f' 'A-F'"],
            text=True,
        ).strip()
        d["guid"] = mac
        cookies = json.loads(
            subprocess.check_output(["wsl", "-d", "Debian", "--", "cat", "/home/teleg/.ipatool/cookies"], text=True)
        )
        d["cookie"] = "; ".join(
            c["Name"] + "=" + c["Value"] for c in cookies if c.get("Domain", "").endswith("apple.com")
        )
        win_tmp.write_text(json.dumps(d), encoding="utf-8")

        print(f"[3/4] Syncing keyring & store_session.json (guid={d['guid']} sf={d['storefront']}) to phone...")
        run_sweet("/var/jb/bin/sh", "-c", "mkdir -p /private/var/local/sapd/ipatool-keyring")
        for kname in ("account", "anisette-v4", "cookies", "kbsync-v1"):
            wsl_copy_to_phone(f"/home/teleg/.ipatool/{kname}", f"/private/var/local/sapd/ipatool-keyring/{kname}", "600")
        run_sweet("rm", "/private/var/local/sapd/store_session.json", check=False)
        run_sweet("--put", str(win_tmp), "/private/var/local/sapd/store_session.json", "644")

        print("[4/4] Seeding ACAccount & restarting App Store daemons...")
        out = run_sweet("/private/var/local/sapd/seed-store-acct", "--seed", "/private/var/local/sapd/store_session.json")
        print(out.strip())
    finally:
        win_tmp.unlink(missing_ok=True)

    run_sweet(
        "/var/jb/bin/sh",
        "-c",
        "rm -f /private/var/tmp/hakios_anisette.log; "
        "killall -9 accountsd amsaccountsd appstored itunesstored AppStore 2>/dev/null || true; "
        "sleep 2; /var/jb/usr/bin/uiopen --bundleid com.apple.AppStore",
    )
    print("[done] Refreshed! Try tapping Get in the App Store now (no PC relay needed).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
