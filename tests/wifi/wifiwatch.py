#!/usr/bin/env python3
"""etc/wifiwatch.sh against a made-up board: what does it do, and when?

Every step of 15 s has a modem state, a link and a gateway.  The commands the
script uses are shell functions here, so it runs on the host in no time.
"""
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
RUN, UP, DOWN = "running", "y", "n"

STUBS = r"""
_i=0
sleep() { [ "$1" = 15 ] || exit 0
	_i=$((_i + 1)); _l=$(sed -n "${_i}p" "$D/steps"); [ -n "$_l" ] || exit 0
	_link=${_l%%|*}; _l=${_l#*|}; _gw=${_l%%|*}; echo "${_l#*|}" > "$D/mpss"; }
ps() { case "$*" in *pid*) echo "    1 init"; echo "   77 modemd";; *) echo modemd;; esac; }
kill() { echo "$((_i * 15)) kill $*" >> "$D/did"; }
ifconfig() { case "$*" in
	wcn0) [ $_link = y ] && echo "status: active inet 10.1.1.2" || echo "status: no network";;
	*) echo "$((_i * 15)) $*" >> "$D/did";; esac; }
route() { echo "default            10.1.1.1  UGS wcn0"; }
ping() { [ $_gw = y ]; }
sync() { :; }
reboot() { echo "$((_i * 15)) reboot" >> "$D/did"; }
"""


def run(steps: list[tuple[str, str, str, int]], reboots: int = 0) -> list[str]:
    text = (ROOT / "etc/wifiwatch.sh").read_text()
    with tempfile.TemporaryDirectory() as d:
        p = pathlib.Path(d)
        (p / "steps").write_text("".join(
            f"{link}|{gw}|{state}\n" * n for state, link, gw, n in steps))
        (p / "did").write_text("")
        if reboots:
            (p / "count").write_text(f"{reboots}\n")
        body = text.replace("PATH=/bin:/sbin:/usr/bin:/usr/sbin\n", "").replace(
            "/var/db/modem/reboots", f"{d}/count").replace(
            "/var/log/wifiwatch\n", f"{d}/log\n", 1)
        body = body.replace("LOG=/var/log/wifiwatch", f"LOG={d}/log")
        subprocess.run(["bash", "-c", f"D={d} MPSS={d}/mpss\n{STUBS}\n{body}"],
                       check=False, timeout=60)
        return (p / "did").read_text().splitlines()


CASES = [
    ("all well", [(RUN, UP, UP, 300)], 0, []),
    ("a crash modemd gets over", [(RUN, UP, UP, 9), ("crashed", DOWN, DOWN, 1),
        ("starting", DOWN, DOWN, 1), (RUN, DOWN, DOWN, 1), (RUN, UP, UP, 50)], 0, []),
    ("a modem that stays away", [(RUN, UP, UP, 9), ("crashed", DOWN, DOWN, 20)], 0,
     ["255 reboot"]),
    ("the driver gave up", [(RUN, UP, UP, 9), ("running, Wi-Fi stuck", DOWN, DOWN, 2),
        ("stopped", DOWN, DOWN, 1), (RUN, UP, UP, 50)], 0, ["165 kill -HUP 77"]),
    ("a silent gateway, down and up helps", [(RUN, UP, UP, 9), (RUN, UP, DOWN, 5),
        (RUN, UP, UP, 9)], 0, ["195 wcn0 down", "195 wcn0 up"]),
    ("a silent gateway, nothing helps", [(RUN, UP, UP, 4), (RUN, UP, DOWN, 24)], 0,
     ["120 wcn0 down", "120 wcn0 up", "240 kill -HUP 77", "300 wcn0 down",
      "300 wcn0 up", "420 reboot"]),
    ("the router off", [(RUN, DOWN, DOWN, 120)], 0, ["900 kill -HUP 77", "1800 reboot"]),
    ("a second reboot waits", [("crashed", DOWN, DOWN, 24)], 1, ["300 reboot"]),
    ("ten good minutes count", [(RUN, UP, DOWN, 12), (RUN, UP, UP, 40), (RUN, UP, DOWN, 12)],
     0, ["60 wcn0 down", "60 wcn0 up", "180 kill -HUP 77", "840 wcn0 down", "840 wcn0 up",
         "960 kill -HUP 77"]),
]


def main() -> int:
    bad = 0
    for name, steps, reboots, want in CASES:
        got = run(steps, reboots)
        if got != want:
            bad += 1
            print(f"FAIL {name}\n  want {want}\n  got  {got}")
    print(f"wifiwatch: {len(CASES) - bad} passed, {bad} failed")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
