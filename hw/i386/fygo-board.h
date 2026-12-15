/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_I386_FYGO_BOARD_H
#define HW_I386_FYGO_BOARD_H

#include "hw/i386/pc.h"

void fygo_board_properties(PCMachineState *pcms);
void fygo_board_finalize_resources(PCMachineState *pcms);

#endif
