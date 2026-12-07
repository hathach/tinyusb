# SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
# SPDX-License-Identifier: MIT
#
# This file is part of the TinyUSB stack.

set(MCU_VARIANT agilex5)

set(LD_FILE_GNU ${CMAKE_CURRENT_LIST_DIR}/agilex5.ld)

function(update_board TARGET)
  target_compile_definitions(${TARGET} PUBLIC
    AGILEX5
    )
endfunction()
