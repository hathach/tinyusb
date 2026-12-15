# SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
# SPDX-License-Identifier: MIT
#
# This file is part of the TinyUSB stack.

set(MCU_VARIANT agilex3)
set(SOC AGILEX3)
# Agilex 3 has the USB 3.1 controller (DWC3) only, no USB 2.0 OTG (DWC2)
set(SOCFPGA_HCD_SUPPORTED dwc3)

function(update_board TARGET)
  target_compile_definitions(${TARGET} PUBLIC
    AGILEX3
    )
endfunction()
