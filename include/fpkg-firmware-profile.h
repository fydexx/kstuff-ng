/* 13.60-only FPKG firmware profile. */
#ifndef KSTUFF_FPKG_FIRMWARE_PROFILE_H
#define KSTUFF_FPKG_FIRMWARE_PROFILE_H
#include <stdint.h>
#include <stddef.h>
#include "fpkg-firmware-policy.h"

enum fpkg_verify_success_abi {
    FPKG_VERIFY_SUCCESS_R14_R15,
    FPKG_VERIFY_SUCCESS_R13_STACK_158,
    FPKG_VERIFY_SUCCESS_R13_STACK_150,
    FPKG_VERIFY_SUCCESS_PACKED_STACK_158,
    FPKG_VERIFY_SUCCESS_PACKED_STACK_150,
};
enum {
    FPKG_REG_RBX = 7,
    FPKG_REG_R12 = 11,
    FPKG_REG_R13 = 12,
    FPKG_REG_R14 = 13,
    FPKG_REG_R15 = 14,
};
struct fpkg_firmware_profile {
    uint32_t firmware, shell_site, shell_call, shell_suspend_call;
    uint16_t cleanup_cmac_call_delta, cleanup_xts_call_delta;
    uint8_t clear_pair_reg, clear_xts_reg, clear_cmac_reg;
    uint8_t clear_result_reg, clear_resume_delta, verify_success_abi;
    uint64_t text_base, data_base, event_head;
    uint64_t phase3_callback, phase4_callback, worker, mailbox;
    uint32_t worker_offset, pending_offset;
    uint16_t pfs_xts_offset, pfs_cmac_offset;
};
static const struct fpkg_firmware_profile fpkg_firmware_profiles[] = {
    {0x1360U, 0x6a3450U, 0x6a3e42U, 0x6a3b6cU,
     0x12bU, 0x15bU, FPKG_REG_R13, FPKG_REG_R14,
     FPKG_REG_R15, FPKG_REG_RBX, 0xaU,
     FPKG_VERIFY_SUCCESS_PACKED_STACK_150,
     UINT64_C(0xffffffff80210000), UINT64_C(0xffffffff80ed0000),
     UINT64_C(0xffffffff83baa778), UINT64_C(0xffffffff8046da50),
     UINT64_C(0xffffffff8046da58), UINT64_C(0xffffffff805889e0),
     UINT64_C(0xffffffff807b4610), 0x198U, 0x1a0U,
     0x474U, 0x478U},
};
static inline const struct fpkg_firmware_profile* fpkg_firmware_profile_for(uint32_t firmware)
{
    return firmware == 0x1360U ? &fpkg_firmware_profiles[0] : 0;
}
#endif
