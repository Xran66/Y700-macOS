#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the board's PMIC GLINK battery and USB-C observer."""
import json
from pathlib import Path
import runpy
import tomllib

repo = Path('/project')
work = Path('/build/power')
work.mkdir(exist_ok=True)
here = Path(__file__).resolve().parent
board = tomllib.loads((repo/'boards/erhai/board.toml').read_text())['power']
if board['battery_layout'] != 'oplus' or not 1 <= board['ucsi_connector'] <= 127:
    raise ValueError('Unsupported battery layout or UCSI connector')
(work/'ErhaiPowerBoard.h').write_text(
    '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
    f'#define ERHAI_PMIC_CHANNEL {json.dumps(board["glink_channel"])}\n'
    f'#define ERHAI_UCSI_CONNECTOR {board["ucsi_connector"]}\n'
    f'#define ERHAI_FIXED_PD_MV {board["fixed_pd_mv"]}\n'
    f'#define ERHAI_PD_INPUT_MAX_UA {board["fixed_pd_max_input_ua"]}\n'
    f'#define ERHAI_PUMP_SOURCE_5V_UA {board["pump_source_5v_input_ua"]}\n'
    f'#define ERHAI_OTG_BOOST_MA {board["otg_boost_ma"]}\n')
import os
power_defs = ['ELDEN_POWER_READONLY=1'] if os.environ.get('ERHAI_BOARD') == 'elden' else []
drivers = runpy.run_path(str(repo/'tools/build-support/drivers.py'))
drivers['compile_driver']('ErhaiPower',
    [here/'ErhaiPower.cpp', here/'AppleSMCBridge.cpp', here/'PowerSource.cpp', here/'protocol/BatteryBattmgr.c',
     here/'Sm8750Power/PortEvents.c'],
    [here, here/'protocol', work, here/'Sm8750Power'],
    defines=power_defs,
    descriptor=here/'ErhaiPower.json')
