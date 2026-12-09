# SPDX-License-Identifier: GPL-3.0-or-later
# test helper: python3 -I service_script.py OUT SHA1 SIZE  -> the service script with a test btstack pin
import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "card"))
import wlcp_card as C
pathlib.Path(sys.argv[1]).write_text(C.service_script(sys.argv[2], int(sys.argv[3])))
