// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// lut_test_shim.h -- Host-test-only single-bin override around the verbatim
// shipping src/strobe_lut.c table.
//
// With no override active (the default), strobe_lut_get() returns the exact
// compiled shipping table entry from src/strobe_lut.c. Specific host tests
// that exercise defensive handling of EMPTY / WIDTH / NO_SLOT0 LUT flags in
// unchanged src/strobe_profile.c and src/shot.c (even when the shipping 12 deg
// LUT has 184/184 strict STROBE_LUT_F_OK bins) may override one (hand, bin)
// entry for the duration of that subtest and MUST clear it before returning.

#ifndef PITRAC_LUT_TEST_SHIM_H
#define PITRAC_LUT_TEST_SHIM_H

#include "strobe_lut.h"
#include <stdbool.h>
#include <stdint.h>

void lut_test_override_set(strobe_hand_t hand, uint32_t bin_mps,
                           const strobe_lut_bin_t *entry);
void lut_test_override_clear(void);
bool lut_test_override_active(void);

#endif // PITRAC_LUT_TEST_SHIM_H
