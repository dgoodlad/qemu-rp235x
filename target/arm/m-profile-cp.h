/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TARGET_ARM_M_PROFILE_CP_H
#define TARGET_ARM_M_PROFILE_CP_H

#include "cpu.h"
#include "qom/object.h"

#define TYPE_M_PROFILE_CP "m-profile-coprocessor"
#define M_PROFILE_CP_STALL (-1)
typedef struct MProfileCP MProfileCP;
typedef struct MProfileCPClass {
    InterfaceClass parent;
    /* Implemented CP0..7; CP10/11 remain the FPU's responsibility. */
    uint8_t mask;
    /* BQL held; return zero, an exception, or M_PROFILE_CP_STALL. */
    int (*execute)(MProfileCP *cp, ARMCPU *cpu, uint32_t insn);
    /* Optional notification after an interrupt abandons a stalled transfer. */
    void (*abandon)(MProfileCP *cp, ARMCPU *cpu);
} MProfileCPClass;

#define M_PROFILE_CP(obj) INTERFACE_CHECK(MProfileCP, (obj), TYPE_M_PROFILE_CP)
DECLARE_CLASS_CHECKERS(MProfileCPClass, M_PROFILE_CP, TYPE_M_PROFILE_CP)

static inline unsigned m_profile_cp_mask(ARMCPU *cpu)
{
    return cpu->m_coprocessor ?
        M_PROFILE_CP_GET_CLASS(cpu->m_coprocessor)->mask : 0;
}

#endif
