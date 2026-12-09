#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate only the wlcp/ folder of a card, without the menu file or manifest (used by the host tests; build_card.py uses it too).

  python3 -I card/gen_wlcp.py OUT_DIR --wlcpd-conf PATH --airplayd-conf PATH [--bonjour-conf PATH] [--no-auto-fw] [--start-target IP:PORT]
                                [--test-build --stock-sha1 H --stock-sha256 H --stock-size N [--wlcpd-bin FILE] [--airplayd-bin FILE]
                                [--bonjour-bin FILE] [--bridge-lib FILE]]

--wlcpd-conf and --airplayd-conf are the private configs (never in this repository); wlcp-bonjour's config comes from --bonjour-conf
or is made from airplayd's. --no-auto-fw leaves out bt/wlcp-fw.sh (the firewall wlcp-guard opens at its start). --start-target
IP:PORT adds the Mac test overlay and its GEM button (wlcpd sends CarPlayStartSession to IP:PORT).
--test-build lets the tests pin a fake btstack instead of the real MU1161 one and marks the version "-test": such a folder is never a
card; only there may --wlcpd-bin, --airplayd-bin, --bonjour-bin and --bridge-lib take other files than the pinned prebuilt ones.
"""
import argparse
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import wlcp_card as C  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--test-build", action="store_true")
    ap.add_argument("--stock-sha1")
    ap.add_argument("--stock-sha256")
    ap.add_argument("--stock-size", type=int)
    ap.add_argument("--wlcpd-conf", required=True)
    ap.add_argument("--wlcpd-bin")
    ap.add_argument("--airplayd-conf", required=True)
    ap.add_argument("--bonjour-conf")
    ap.add_argument("--airplayd-bin")
    ap.add_argument("--bonjour-bin")
    ap.add_argument("--bridge-lib")
    ap.add_argument("--no-auto-fw", dest="auto_fw", action="store_false", default=True)
    ap.add_argument("--start-target")
    a = ap.parse_args()
    stock = None
    if a.stock_sha1 or a.stock_sha256 or a.stock_size:
        if not (a.stock_sha1 and a.stock_sha256 and a.stock_size):
            sys.exit("--stock-sha1, --stock-sha256 and --stock-size go together")
        stock = (a.stock_sha1, a.stock_sha256, a.stock_size)
    version, entries = C.generate(a.out, stock=stock, test_build=a.test_build, wlcpd_conf=a.wlcpd_conf, wlcpd_bin=a.wlcpd_bin,
                                 airplayd_conf=a.airplayd_conf, bonjour_conf=a.bonjour_conf, airplayd_bin=a.airplayd_bin,
                                 bonjour_bin=a.bonjour_bin, bridge_lib=a.bridge_lib, auto_fw=a.auto_fw, start_target=a.start_target)
    print(version, "buttons:", len(entries))


if __name__ == "__main__":
    main()
