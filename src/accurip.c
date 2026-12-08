/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's accurip.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later. Only the HTTP call
 * changes, to audiodump's libcurl wrapper.
 */

#include <stdlib.h>

#include "accurip.h"
#include "riplog.h"
#include "bytestream.h"
#include "http.h"

#define ACCURIP_DB_BASE_URL "http://www.accuraterip.com/accuraterip"

int crip_get_accurip_ids(ad_ctx *ctx, uint32_t *id_type_1, uint32_t *id_type_2,
                         uint32_t *cddb_id)
{
    int audio_tracks = 0;
    uint64_t idt1 = 0x0;
    uint64_t idt2 = 0x0;

    /* AccurateRip drops data tracks from the TOC and renumbers the audio
     * tracks to be consecutive, but keeps the disc's real lead-out, with
     * any trailing data track still in front of it. */
    for (int i = 0; i < ctx->nb_cd_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        if (t->track_is_data)
            continue;

        audio_tracks++;
        idt1 += t->start_lsn;
        idt2 += (t->start_lsn ? t->start_lsn : 1) * audio_tracks;
    }

    lsn_t last = ctx->end_lsn + 1;
    idt1 += last;
    idt2 += last * (audio_tracks + 1);

    idt1 &= 0xffffffff;
    idt2 &= 0xffffffff;

    *id_type_1 = idt1;
    *id_type_2 = idt2;

    /* The database URL carries a FreeDB ID computed over the full TOC,
     * data tracks and the real lead-out included, unlike the printed one,
     * which follows libdiscid in leaving trailing data tracks out. */
    uint32_t sum = 0;
    for (int i = 0; i < ctx->nb_cd_tracks; i++) {
        uint32_t m = (ctx->tracks[i].start_lsn + 150) / 75;
        while (m > 0) {
            sum += m % 10;
            m /= 10;
        }
    }

    uint32_t len = (last + 150) / 75 - (ctx->tracks[0].start_lsn + 150) / 75;
    *cddb_id = ((sum % 0xff) << 24) | (len << 8) | ctx->nb_cd_tracks;

    return audio_tracks;
}

static int cmp_conf(const void *a, const void *b)
{
    return ((CRIPAccuDBEntry *)a)->confidence - ((CRIPAccuDBEntry *)b)->confidence;
}

int crip_fill_accurip(ad_ctx *ctx)
{
    int ret = 0;
    ad_http_resp rctx = { 0 };

    if (ctx->settings.disable_accurip)
        return 0;

    /* Get both accurip disc IDs and the FreeDB ID the URL wants */
    uint32_t id_type_1, id_type_2, cddb_id;
    int audio_tracks = crip_get_accurip_ids(ctx, &id_type_1, &id_type_2, &cddb_id);
    if (!audio_tracks) {
        ad_log(ctx, "Disc has no audio tracks, skipping AccuRIP DB!\n");
        goto end;
    }

    /* Format all the data in the needed way */
    char id_type_1_s[9] = { 0 };
    snprintf(id_type_1_s, sizeof(id_type_1_s), "%08x", id_type_1);

    /* Finally compose the URL */
    char request_url[512] = { 0 };
    snprintf(request_url, sizeof(request_url), "%s/%c/%c/%c/dBAR-%.3d-%s-%08x-%08x.bin",
             ad_url_accurip(),
             id_type_1_s[7], id_type_1_s[6], id_type_1_s[5],
             audio_tracks, id_type_1_s, id_type_2, cddb_id);

    if (ad_http_get(request_url, 0, &rctx) < 0) {
        ad_log(ctx, "Unable to get AccuRIP DB data: %s\n", rctx.error);
        ctx->ar_db_status = CYANRIP_ACCUDB_ERROR;
        goto end;
    }

    /* Filter out the majority of 404 errors here */
    if (rctx.status >= 400) {
        ad_log(ctx, "Unable to get AccuRIP DB data: missing entry!\n");
        ctx->ar_db_status = CYANRIP_ACCUDB_NOT_FOUND;
        goto end;
    }

    const char *content_type = rctx.content_type;

    /* If we have a binary we're pretty sure we've found a match */
    if (!rctx.data) {
        ad_log(ctx, "Unable to get AccuRIP DB data: missing entry!\n");
        ctx->ar_db_status = CYANRIP_ACCUDB_NOT_FOUND;
        goto end;
    } else if (!content_type || strcmp(content_type, "application/octet-stream")) {
        /* Atrocious heuristics to determine whether we have an error or binary data, don't look */
        const char *html_loc = strstr((const char *)rctx.data, "html");
        if (html_loc && (html_loc - (char *)rctx.data) < 64) {
            /* If we have "html" in the first 64 bytes its likely an error.
             * This is painful to write. */
            ad_log(ctx, "Unable to get AccuRIP DB data: missing entry!\n");
            ctx->ar_db_status = CYANRIP_ACCUDB_NOT_FOUND;
            goto end;
        }
    }

    GetByteContext gbc = { 0 };
    bytestream2_init(&gbc, rctx.data, rctx.size);

    ctx->ar_db_status = CYANRIP_ACCUDB_FOUND;

    int entry_size = 1 + 12 + audio_tracks * (1 + 8);

    if (rctx.size % entry_size) {
        ad_log(ctx, "AccuRIP DB data error, got unexpected number of bytes!\n");
        ctx->ar_db_status = CYANRIP_ACCUDB_ERROR;
        goto end;
    }

    int nb_entries = rctx.size / entry_size;

    for (int i = 0; i < nb_entries; i++) {
        if (bytestream2_get_byte(&gbc) != audio_tracks ||
            bytestream2_get_le32(&gbc) != id_type_1 ||
            bytestream2_get_le32(&gbc) != id_type_2 ||
            bytestream2_get_le32(&gbc) != cddb_id) {
            if (ctx->ar_db_status != CYANRIP_ACCUDB_FOUND)
                ctx->ar_db_status = CYANRIP_ACCUDB_MISMATCH;
            bytestream2_skip(&gbc, entry_size - (bytestream2_tell(&gbc) % entry_size));
            continue;
        }

        ctx->ar_db_status = CYANRIP_ACCUDB_FOUND;

        /* One entry per audio track, data tracks have none */
        for (int j = 0; j < ctx->nb_cd_tracks; j++) {
            ad_track *t = &ctx->tracks[j];
            if (t->track_is_data)
                continue;

            int confidence = bytestream2_get_byte(&gbc);
            uint32_t checksum = bytestream2_get_le32(&gbc);
            uint32_t checksum_450 = bytestream2_get_le32(&gbc);

            t->ar_db_entries = av_realloc(t->ar_db_entries,
                                          sizeof(CRIPAccuDBEntry) * (t->ar_db_nb_entries + 1));

            t->ar_db_status = CYANRIP_ACCUDB_FOUND;
            t->ar_db_entries[t->ar_db_nb_entries].confidence = confidence;
            t->ar_db_entries[t->ar_db_nb_entries].checksum = checksum;
            t->ar_db_entries[t->ar_db_nb_entries].checksum_450 = checksum_450;
            t->ar_db_max_confidence = FFMAX(confidence, t->ar_db_max_confidence);

            t->ar_db_nb_entries++;
        }
    }

    for (int i = 0; i < ctx->nb_cd_tracks; i++) {
        ad_track *t = &ctx->tracks[i];
        if (t->ar_db_nb_entries)
            qsort(t->ar_db_entries, t->ar_db_nb_entries, sizeof(CRIPAccuDBEntry), cmp_conf);
    }

end:
    ad_http_resp_free(&rctx);

    return ret;
}

int crip_find_ar(ad_track *t, uint32_t checksum, int is_450)
{
    if (t->ar_db_status != CYANRIP_ACCUDB_FOUND)
        return 0;

    for (int i = 0; i < t->ar_db_nb_entries; i++) {
        CRIPAccuDBEntry *e = &t->ar_db_entries[i];
        if (is_450 && e->checksum_450 == checksum)
            return e->confidence;
        else if (e->checksum == checksum)
            return e->confidence;
    }

    return -1;
}
