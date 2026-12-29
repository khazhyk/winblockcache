/*
 * winblockcache - Castagnoli CRC32C (polynomial 0x82F63B78 reflected)
 *
 * Self-contained, zero external dependencies, deterministic in both
 * Windows kernel mode and user mode.
 */

#include "dmcache_pal.h"

static dmc_u32 g_crc32c_table[256];
static dmc_bool g_crc32c_init = DMC_FALSE;

static void dmc_crc32c_init_table(void) {
    dmc_u32 i;
    dmc_u32 j;
    for (i = 0; i < 256U; ++i) {
        dmc_u32 crc = i;
        for (j = 0; j < 8U; ++j) {
            if (crc & 1U) {
                crc = (crc >> 1) ^ 0x82F63B78U;
            } else {
                crc >>= 1;
            }
        }
        g_crc32c_table[i] = crc;
    }
    g_crc32c_init = DMC_TRUE;
}

dmc_u32 dmc_crc32c(dmc_u32 seed, const void *data, dmc_size_t len) {
    const dmc_u8 *bytes = (const dmc_u8 *)data;
    dmc_u32 crc = ~seed;
    dmc_size_t i;

    if (!g_crc32c_init) {
        dmc_crc32c_init_table();
    }

    for (i = 0; i < len; ++i) {
        crc = g_crc32c_table[(crc ^ bytes[i]) & 0xFFU] ^ (crc >> 8);
    }

    return ~crc;
}
