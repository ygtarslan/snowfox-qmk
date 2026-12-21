// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal compiler_support.h for the Phase 06 native handoff harness.
#pragma once

#ifndef PACKED
#    define PACKED __attribute__((__packed__))
#endif
#ifndef STATIC_ASSERT
#    define STATIC_ASSERT _Static_assert
#endif
