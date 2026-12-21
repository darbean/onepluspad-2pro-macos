#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the native service using the pinned build environment."""
from pathlib import Path
import runpy
here = Path(__file__).resolve().parent
drivers = runpy.run_path('/project/tools/build-support/drivers.py')
# DpSurvey.h includes Sm8750Dpu's and Sm8750UsbHost's read-only survey headers; their board headers come from INCLUDE.
include = [here, drivers['INCLUDE'],
           drivers['DRIVERS'] / 'soc/display/Sm8750Dpu',
           drivers['DRIVERS'] / 'soc/usb/host/Sm8750UsbHost',
           drivers['DRIVERS'] / 'soc/usb/Sm8750Dwc3']
drivers['compile_driver']('Sm8750Dp', [here/'Sm8750Dp.cpp'],
    include, descriptor=here/'Sm8750Dp.json')
