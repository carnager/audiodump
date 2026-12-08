/*
 * This file is part of audiodump.
 *
 * Copied unchanged from cyanrip's checksums.h (https://github.com/cyanreg/cyanrip)
 * but for the context type names, Copyright (C) cyanrip's authors,
 * LGPL-2.1-or-later.
 */
#pragma once

#include <stdint.h>
#include <libavutil/crc.h>

#include "audiodump.h"

typedef struct cyanrip_checksum_ctx {
    const AVCRC *eac_ctx;
    uint32_t eac_crc;
    uint32_t acu_start;
    uint32_t acu_end;
    uint32_t acu_mult;
    uint32_t acu_sum_1;
    uint32_t acu_sum_1_450;
    uint32_t acu_sum_2;
} cyanrip_checksum_ctx;

static inline void crip_init_checksum_ctx(ad_ctx *ctx, cyanrip_checksum_ctx *s, ad_track *t)
{
    s->eac_ctx   = av_crc_get_table(AV_CRC_32_IEEE_LE);
    s->eac_crc   = UINT32_MAX;
    s->acu_start = 0;
    s->acu_end   = t->nb_samples;
    s->acu_mult  = 1;
    s->acu_sum_1 = 0x0;
    s->acu_sum_1_450 = 0x0;
    s->acu_sum_2 = 0x0;

    t->computed_crcs = 0;

    if (t->acurip_track_is_first)
        s->acu_start += (CDIO_CD_FRAMESIZE_RAW * 5) >> 2;
    if (t->acurip_track_is_last)
        s->acu_end   -= (CDIO_CD_FRAMESIZE_RAW * 5) >> 2;
}

static inline void crip_process_checksums(cyanrip_checksum_ctx *s, const uint8_t *data, int bytes)
{
    if (!bytes)
        return;

    s->eac_crc = av_crc(s->eac_ctx, s->eac_crc, data, bytes);

    /* Loop over samples */
    for (int j = 0; j < (bytes >> 2); j++) {
        if (s->acu_mult >= s->acu_start && s->acu_mult <= s->acu_end) {
            uint32_t val = AV_RL32(&data[j*4]);
            uint64_t tmp = (uint64_t)val  * (uint64_t)s->acu_mult;
            uint32_t lo  = (uint32_t)(tmp & (uint64_t)UINT32_MAX);
            uint32_t hi  = (uint32_t)(tmp / (uint64_t)0x100000000);
            s->acu_sum_1 += s->acu_mult * val;
            s->acu_sum_2 += hi;
            s->acu_sum_2 += lo;
        }
        if (((s->acu_mult - 1) >= (450 * (CDIO_CD_FRAMESIZE_RAW >> 2))) &&
            ((s->acu_mult - 1)  < (451 * (CDIO_CD_FRAMESIZE_RAW >> 2)))) {
            uint32_t mult = s->acu_mult - (450 * (CDIO_CD_FRAMESIZE_RAW >> 2));
            s->acu_sum_1_450 += AV_RL32(&data[j*4]) * mult;
        }
        s->acu_mult++;
    }
}

static inline void crip_finalize_checksums(cyanrip_checksum_ctx *s, ad_track *t)
{
    t->computed_crcs = 1;
    t->eac_crc = s->eac_crc ^ UINT32_MAX;
    t->acurip_checksum_v1 = s->acu_sum_1;
    t->acurip_checksum_v1_450 = s->acu_sum_1_450;
    t->acurip_checksum_v2 = s->acu_sum_2;
}
