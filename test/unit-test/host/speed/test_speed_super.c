// SPDX-License-Identifier: MIT
#include "tusb_option.h"
#include "common/tusb_common.h"

TU_VERIFY_STATIC((CFG_TUD_SPEED_SUPER != 0) == EXPECT_DEVICE_SS, "SuperSpeed follows the port unless CFG_TUD_MAX_SPEED caps it");
TU_VERIFY_STATIC(!CFG_TUD_SPEED_SUPER || TUD_OPT_HIGH_SPEED, "a SuperSpeed build keeps high speed for the USB2 link");

int main(void) {
  return 0;
}
