/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cyanrip_main.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later.
 */

#include "offset.h"
#include "rip.h"
#include "disc.h"
#include "discid.h"
#include "accurip.h"
#include "riplog.h"

static int search_for_offset(ad_ctx *ctx, ad_track *t, int *offset_found,
                             const uint8_t *mem, int dir,
                             int guess, int bytes)
{
    if (guess) {
        const uint8_t *start_addr = mem + guess*4;
        uint32_t accurip_v1 = 0x0;
        for (int j = 0; j < (CDIO_CD_FRAMESIZE_RAW >> 2); j++)
            accurip_v1 += AV_RL32(&start_addr[j*4]) * (j + 1);
        if (crip_find_ar(t, accurip_v1, 1) == t->ar_db_max_confidence && accurip_v1) {
            *offset_found = guess;
            return 1;
        }
    }

    for (int byte_off = ((dir < 0) * 4); byte_off < bytes; byte_off += 4) {
        if (ad_should_stop(ctx))
            return 0;

        int offset = dir * (byte_off >> 2);
        if (guess == offset)
            continue;

        const uint8_t *start_addr = mem + dir * byte_off;
        uint32_t accurip_v1 = 0x0;
        for (int j = 0; j < (CDIO_CD_FRAMESIZE_RAW >> 2); j++)
            accurip_v1 += AV_RL32(&start_addr[j*4]) * (j + 1);
        if (crip_find_ar(t, accurip_v1, 1) == t->ar_db_max_confidence && accurip_v1) {
            *offset_found = offset;
            return 1;
        }
    }

    return 0;
}

/* Returns whether an offset was found */
static int search_for_drive_offset(ad_ctx *ctx, int range, ad_offset_result *res)
{
    int had_ar = 0, did_check = 0;
    int offset_found = 0, offset_found_samples = 0;
    uint8_t *mem = av_malloc(2 * range * CDIO_CD_FRAMESIZE_RAW);

    if (!mem || ctx->ar_db_status != CYANRIP_ACCUDB_FOUND)
        goto end;

    for (int t_idx = 0; t_idx < ctx->nb_tracks; t_idx++) {
        ad_track *t = &ctx->tracks[t_idx];
        lsn_t start = cdio_get_track_lsn(ctx->cdio, t->cd_track_number);
        lsn_t end = cdio_get_track_last_lsn(ctx->cdio, t->cd_track_number);

        if (ctx->tracks[t_idx].ar_db_status != CYANRIP_ACCUDB_FOUND)
            continue;
        else
            had_ar |= 1;

        if ((end - start) < (450 + range))
            continue;

        did_check |= 1;

        /* Set start/end ranges */
        start += 450 - range;
        end = start + 2*range;

        size_t bytes = 0;

        ad_log(ctx, "Loading data for track %i...\n", t->number);
        cdio_paranoia_seek(ctx->paranoia, start, SEEK_SET);
        for (int i = 0; i < 2*range; i++) {
            const uint8_t *data = cyanrip_read_frame(ctx);
            memcpy(mem + bytes, data, CDIO_CD_FRAMESIZE_RAW);
            bytes += CDIO_CD_FRAMESIZE_RAW;
            ad_report_progress(ctx, t, i + 1, 2*range);
            if (ad_should_stop(ctx)) {
                ad_log(ctx, "Stopping, offset finding incomplete!\n");
                goto end;
            }
        }

        int found, offset;
        int dir = (offset_found && (offset_found_samples < 0)) ? -1 : +1;

        ad_log(ctx, "Data loaded, searching for offsets...\n");

        found = search_for_offset(ctx, t, &offset, mem + (bytes >> 1), dir, offset_found_samples,
                                  range * CDIO_CD_FRAMESIZE_RAW);
        if (!found)
            found = search_for_offset(ctx, t, &offset, mem + (bytes >> 1), -dir, 0,
                                      range * CDIO_CD_FRAMESIZE_RAW);

        if (!found) {
            ad_log(ctx, "Nothing found for track %i%s\n", t->number,
                   t_idx != (ctx->nb_tracks - 1) ? ", trying another track" : "");
        } else if (!offset_found) {
            offset_found_samples = offset;
            offset_found++;
            ad_log(ctx, "Offset of %c%i found in track %i%s\n",
                   offset >= 0 ? '+' : '-', abs(offset), t->number,
                   t_idx != (ctx->nb_tracks - 1) ? ", trying to confirm with another track" : "");
        } else if (offset_found_samples == offset) {
            offset_found++;
            ad_log(ctx, "Offset of %c%i confirmed (confidence: %i) in track %i%s\n",
                   offset >= 0 ? '+' : '-', abs(offset), offset_found, t->number,
                   t_idx != (ctx->nb_tracks - 1) ? ", trying to confirm with another track" : "");
        } else {
            ad_log(ctx, "New offset of %c%i found at track %i, scrapping old offset of %c%i%s\n",
                   offset >= 0 ? '+' : '-', abs(offset), t->number,
                   offset_found_samples >= 0 ? '+' : '-', abs(offset_found_samples),
                   t_idx != (ctx->nb_tracks - 1) ? ", trying to confirm with another track" : "");
            offset_found_samples = offset;
            offset_found = 1;
        }
    }

end:
    av_free(mem);

    if (!offset_found) {
        if (ad_should_stop(ctx)) {
            snprintf(res->error, sizeof(res->error), "stopped");
        } else if (!had_ar) {
            ad_error(ctx, "No track had AccuRip entry, cannot find offset!\n");
            snprintf(res->error, sizeof(res->error),
                     "AccurateRip knows none of the disc's tracks");
        } else if (had_ar && !did_check) {
            ad_error(ctx, "No track was long enough, unable to find drive offset!\n");
            snprintf(res->error, sizeof(res->error), "no track is long enough");
        } else if (range < 6 * 16) {
            ad_log(ctx, "Was not able to find drive offset with a radius of %i frames"
                   ", trying again with a larger radius...\n", range);
            return search_for_drive_offset(ctx, 2*range, res);
        } else {
            ad_error(ctx, "Was not able to find drive offset with a radius of %i frames!\n", range);
            snprintf(res->error, sizeof(res->error), "no offset found");
        }
        return 0;
    }

    ad_log(ctx, "Drive offset of %c%i found (confidence: %i)!\n",
           offset_found_samples >= 0 ? '+' : '-', abs(offset_found_samples), offset_found);
    res->found = 1;
    res->offset = offset_found_samples;
    res->confidence = offset_found;
    return 1;
}

int ad_offset_find(const char *dev_path, const ad_callbacks *cb, atomic_int *stop,
                   ad_offset_result *res)
{
    memset(res, 0, sizeof(*res));

    ad_ctx *ctx = av_mallocz(sizeof(*ctx));
    if (!ctx)
        return AVERROR(ENOMEM);

    ad_settings_default(&ctx->settings);
    ctx->settings.dev_path = (char *)dev_path;
    if (cb)
        ctx->cb = *cb;
    ctx->stop = stop;

    ad_log(ctx, "Searching for drive offset, with AccurateRip...\n");

    if (ad_disc_open(ctx) < 0) {
        snprintf(res->error, sizeof(res->error), "no readable audio disc in %s", dev_path);
        av_free(ctx);
        return AVERROR(EINVAL);
    }

    crip_fill_discid(ctx);
    crip_fill_accurip(ctx);

    if (ctx->ar_db_status != CYANRIP_ACCUDB_FOUND) {
        ad_error(ctx, "AccurateRip does not know this disc, cannot find the offset with it!\n");
        snprintf(res->error, sizeof(res->error), "AccurateRip does not know this disc");
    } else {
        search_for_drive_offset(ctx, 6, res);
    }

    for (int i = 0; i < ctx->nb_tracks; i++) {
        av_freep(&ctx->tracks[i].ar_db_entries);
        av_dict_free(&ctx->tracks[i].meta);
    }
    av_dict_free(&ctx->meta);
    av_freep(&ctx->mb_submission_url);
    ad_disc_close(ctx);
    av_free(ctx);

    return res->found ? 0 : AVERROR(ENOENT);
}
