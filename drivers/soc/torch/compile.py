#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the native service using the pinned build environment."""
import os
from pathlib import Path
import runpy

here = Path(__file__).resolve().parent
drivers = runpy.run_path("/project/tools/build-support/drivers.py")
board = os.environ.get("ERHAI_BOARD", "erhai")
defines = ["ERHAI_BOARD_ELDEN=1"] if board == "elden" else []
drivers["compile_driver"](
    "Sm8750Torch",
    [here / "Sm8750Torch.cpp"],
    [here, drivers["INCLUDE"]],
    defines=defines,
    descriptor=here / "Sm8750Torch.json",
)
