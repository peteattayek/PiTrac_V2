// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// lut_test_shim.c -- Host-test-only wrapper compiling the verbatim shipping
// ../src/strobe_lut.c without modifying any production source file.

#include "lut_test_shim.h"

#define strobe_lut_get pitrac_real_strobe_lut_get
#include "../src/strobe_lut.c"
#undef strobe_lut_get

static bool             s_override_active;
static strobe_hand_t    s_override_hand;
static uint32_t         s_override_bin;
static strobe_lut_bin_t s_override_entry;

void lut_test_override_set(strobe_hand_t hand, uint32_t bin_mps,
                           const strobe_lut_bin_t *entry) {
    if (!entry) {
        s_override_active = false;
        return;
    }
    s_override_hand   = hand;
    s_override_bin    = bin_mps;
    s_override_entry  = *entry;
    s_override_active = true;
}

void lut_test_override_clear(void) {
    s_override_active = false;
}

bool lut_test_override_active(void) {
    return s_override_active;
}

const strobe_lut_bin_t *strobe_lut_get(strobe_hand_t hand, uint32_t bin_mps) {
    if (s_override_active && hand == s_override_hand && bin_mps == s_override_bin) {
        return &s_override_entry;
    }
    return pitrac_real_strobe_lut_get(hand, bin_mps);
}
