/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.c (https://github.com/cyanreg/cyanrip):
 * cyanrip_rip_data_track, crip_read_raw_frame, data_sector_edc_ok.
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#include <errno.h>

#include <cdio/mmc.h>
#include <cdio/mmc_ll_cmds.h>
#include <cdio/read.h>

#include <libavutil/crc.h>

#include "data.h"
#include "disc.h"
#include "rip.h"
#include "riplog.h"

/* Reads one raw 2352 byte sector. Data tracks can't go through paranoia,
 * which only knows how to read audio, so go to the device directly. */
static int crip_read_raw_frame(ad_ctx *ctx, uint8_t *data, lsn_t lsn)
{
    /* MMC READ CD asking for every field but the subchannel. Sync (12),
     * header (4), subheader (8, mode 2 only), user data and EDC/ECC add up
     * to a full frame no matter which mode the sector turns out to be in. */
    if (ctx->data_read_method != CRIP_DATA_READ_CDIO &&
        mmc_read_cd(ctx->cdio, data, lsn, CDIO_MMC_READ_TYPE_ANY, false, true,
                    0x3, true, true, 0, 0, CDIO_CD_FRAMESIZE_RAW,
                    1) == DRIVER_OP_SUCCESS) {
        ctx->data_read_method = CRIP_DATA_READ_MMC;
        return 0;
    }

    /* Disc images and anything else without raw MMC reads. Despite the name
     * the image drivers hand back whole unprocessed sectors here. */
    if (ctx->data_read_method != CRIP_DATA_READ_MMC &&
        cdio_read_audio_sectors(ctx->cdio, data, lsn, 1) == DRIVER_OP_SUCCESS) {
        ctx->data_read_method = CRIP_DATA_READ_CDIO;
        return 0;
    }

    return AVERROR_EXTERNAL;
}

/* Whether a raw sector's EDC matches its contents, -1 if it has none: mode 0,
 * formless mode 2, or a mode 2 form 2 sector without the optional EDC */
static int data_sector_edc_ok(const AVCRC *edc, const uint8_t *s)
{
    static const uint8_t sync[12] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff,
                                      0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    if (memcmp(s, sync, sizeof(sync)))
        return 0;

    switch (s[15]) {
    case 1:
        return av_crc(edc, 0, s, 2064) == AV_RL32(&s[2064]);
    case 2:
        /* CD-ROM XA repeats the subheader, formless mode 2 has none */
        if (memcmp(&s[16], &s[20], 4))
            return -1;
        if (!(s[18] & 0x20))
            return av_crc(edc, 0, &s[16], 2056) == AV_RL32(&s[2072]);
        if (!AV_RL32(&s[2348]))
            return -1;
        return av_crc(edc, 0, &s[16], 2332) == AV_RL32(&s[2348]);
    default:
        return -1;
    }
}

/* Copies a data track out sector by sector, as a raw 2352 byte binary,
 * which is what the CUE sheet the rip generates references. */
int cyanrip_rip_data_track(ad_ctx *ctx, ad_track *t)
{
    int ret = 0;
    FILE *file = NULL;
    uint8_t *data = NULL;
    const char *path = t->path;

    file = fopen(path, "wb");
    if (!file) {
        ret = AVERROR(errno);
        ad_error(ctx, "Couldn't open path \"%s\" for writing: %s!\n",
                 path, av_err2str(ret));
        goto end;
    }

    data = av_malloc(CDIO_CD_FRAMESIZE_RAW);
    if (!data) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    const AVCRC *crc_table = av_crc_get_table(AV_CRC_32_IEEE_LE);
    uint32_t crc = UINT32_MAX;

    /* ECMA-130's EDC, x^32 + x^31 + x^16 + x^15 + x^4 + x^3 + x + 1, LSB first */
    AVCRC edc_table[257];
    av_crc_init(edc_table, 1, 32, 0xD8018001, sizeof(edc_table));

    t->edc_sectors = t->edc_errors = 0;

    /* What the TOC says the track is can be wrong, the sectors can't */
    int nb_mode[3] = { 0 };

    const int start_err = ctx->total_error_count;

    for (int i = 0; i < t->frames; i++) {
        /* Detect disc removals */
        if (get_media_changed(ctx)) {
            ad_error(ctx, "\nDrive media changed, stopping!\n");
            ret = AVERROR(EINVAL);
            goto end;
        }

        /* Some drives return damaged sectors without signalling an error,
         * which only the EDC tells apart */
        int err = crip_read_raw_frame(ctx, data, t->start_lsn + i);
        int edc = err ? 0 : data_sector_edc_ok(edc_table, data);
        for (int j = 0; (err || !edc) && (j < ctx->settings.max_retries); j++) {
            err = crip_read_raw_frame(ctx, data, t->start_lsn + i);
            edc = err ? 0 : data_sector_edc_ok(edc_table, data);
        }

        if (err) {
            ad_error(ctx, "\nFrame read failed at LSN %i!\n", t->start_lsn + i);
            memset(data, 0, CDIO_CD_FRAMESIZE_RAW);
            ctx->total_error_count++;
        } else {
            if (data[15] == 1 || data[15] == 2)
                nb_mode[data[15]]++;

            if (edc >= 0)
                t->edc_sectors++;
            if (!edc) {
                ad_error(ctx, "\nSector EDC mismatch at LSN %i!\n", t->start_lsn + i);
                t->edc_errors++;
                ctx->total_error_count++;
            }
        }

        /* Stop now if requested */
        if (ad_should_stop(ctx)) {
            ad_log(ctx, "\nStopping, ripping incomplete!\n");
            ctx->total_error_count++;
            goto end;
        }

        crc = av_crc(crc_table, crc, data, CDIO_CD_FRAMESIZE_RAW);

        if (fwrite(data, CDIO_CD_FRAMESIZE_RAW, 1, file) != 1) {
            ret = AVERROR(errno);
            ad_error(ctx, "\nError writing to \"%s\": %s!\n",
                     path, av_err2str(ret));
            goto end;
        }

        ctx->frames_read++;

        /* Report progress */
        t->errors = ctx->total_error_count - start_err;
        ad_report_progress(ctx, t, i + 1, t->frames);
    }

    if (nb_mode[1] || nb_mode[2])
        t->data_mode = nb_mode[2] > nb_mode[1] ? 2 : 1;

    t->eac_crc = crc ^ UINT32_MAX;
    t->computed_crcs = 1;

    ad_log_term(ctx, "\n");

    if (ctx->total_error_count - start_err)
        ad_log(ctx, "Track %i ripped with errors.\n", t->number);
    else
        ad_log(ctx, "Track %i ripped successfully!\n", t->number);

end:
    if (file && fclose(file) && !ret) {
        ret = AVERROR(errno);
        ad_error(ctx, "Error writing to \"%s\": %s!\n",
                 path, av_err2str(ret));
    }

    av_free(data);

    if (ret)
        ctx->total_error_count++;

    return ret;
}
