/*
 * This file is part of audiodump.
 *
 * Ported from cyanrip's cue_writer.c (https://github.com/cyanreg/cyanrip),
 * Copyright (C) cyanrip's authors, LGPL-2.1-or-later. One output format, so
 * one sheet; it keeps writing one FILE per track, which Melody reads as
 * whole files.
 */

#include <errno.h>
#include <libavutil/bprint.h>

#include "riplog.h"
#include "cue.h"

int ad_cue_init(ad_ctx *ctx, const char *path)
{
    ctx->cuefile = fopen(path, "wb+");

    if (!ctx->cuefile) {
        int err = AVERROR(errno);
        ad_error(ctx, "Couldn't open path \"%s\" for writing: %s!\n",
                 path, av_err2str(err));
        return err;
    }

    return 0;
}

/* CUE sheets have no way of escaping a quote inside a quoted string, so
 * replace them the way file names get them, and keep values on one line */
static char *cue_str(ad_ctx *ctx, const char *str)
{
    int quote = 0;
    char *ret = NULL;
    AVBPrint bp;

    if (!str)
        return NULL;

    av_bprint_init(&bp, 0, AV_BPRINT_SIZE_UNLIMITED);
    for (; *str; str++) {
        if (*str == '"') {
            av_bprintf(&bp, "%s", quote ? "”" : "“");
            quote ^= 1;
        } else if (*str == '\n' || *str == '\r') {
            av_bprint_chars(&bp, ' ', 1);
        } else {
            av_bprint_chars(&bp, *str, 1);
        }
    }

    av_bprint_finalize(&bp, &ret);
    return ret;
}

#define CLOG(FORMAT, DICT, TAG)                                                \
    do {                                                                       \
        char *val = cue_str(ctx, dict_get(DICT, TAG));                         \
        if (val)                                                               \
            fprintf(ctx->cuefile, FORMAT, val);                                \
        av_free(val);                                                          \
    } while (0)

void ad_cue_start(ad_ctx *ctx)
{
    if (!ctx->cuefile)
        return;

    CLOG("REM MUSICBRAINZ_ID \"%s\"\n", ctx->meta, "musicbrainz_discid");
    CLOG("REM DISCID \"%s\"\n", ctx->meta, "cddb");

    const AVDictionaryEntry *d = NULL;
    while ((d = av_dict_get(ctx->meta, "", d, AV_DICT_IGNORE_SUFFIX))) {
        if (strcmp(d->key, "musicbrainz_discid") && strcmp(d->key, "cddb") &&
            strcmp(d->key, "disc_mcn") && strcmp(d->key, "album_artist") &&
            strcmp(d->key, "album") && strcmp(d->key, "title")) {
            char *tmp = av_strdup(d->key);
            char *val = cue_str(ctx, d->value);
            for (int i = 0; tmp[i]; i++)
                tmp[i] = av_toupper(tmp[i]);
            fprintf(ctx->cuefile, "REM %s \"%s\"\n", tmp, val);
            av_free(val);
            av_free(tmp);
        }
    }

    CLOG("CATALOG %s\n", ctx->meta, "disc_mcn");
    CLOG("PERFORMER \"%s\"\n", ctx->meta, "album_artist");
    CLOG("TITLE \"%s\"\n", ctx->meta, "album");
}

void ad_cue_track(ad_ctx *ctx, ad_track *t)
{
    char time_00[16];
    char time_01[16];

    if (!ctx->cuefile)
        return;

    /* Finish over the pregap which has been appended to the last track */
    const int write_appended_pregap = (
        t->pregap_lsn != CDIO_INVALID_LSN && t->pregap_lsn != t->start_lsn && t->pt
        && t->dropped_pregap_start == CDIO_INVALID_LSN
        && t->merged_pregap_end == CDIO_INVALID_LSN);
    if (write_appended_pregap) {
        fprintf(ctx->cuefile, "  TRACK %02d AUDIO\n", t->number);

        CLOG("    TITLE \"%s\"\n", t->meta, "title");
        CLOG("    PERFORMER \"%s\"\n", t->meta, "artist");

        cyanrip_frames_to_cue(t->pregap_lsn - t->pt->start_lsn_sig, time_00);
        fprintf(ctx->cuefile, "    INDEX 00 %s\n", time_00);
    }

    /* A hidden track split off track 1 can't be track 0, which CUE sheets
     * don't have, so its file holds track 1's INDEX 00 instead, and track
     * 1's own file only its INDEX 01 */
    const int htoa = t->number == 0 && t->nt && !t->track_is_data;
    const int after_htoa = t->pt && t->pt->number == 0 && !t->pt->track_is_data;
    const ad_track *tm = htoa ? t->nt : t; /* Whose TRACK this file starts */

    /* Reference the file relative to the CUE sheet's own directory */
    const char *path = t->path ? t->path : "";
    const char *name = path;
    if (ctx->cue_path) {
        const char *sep = strrchr(ctx->cue_path, '/');
        size_t plen = sep ? (sep - ctx->cue_path) + 1 : 0;
        if (plen && !strncmp(path, ctx->cue_path, plen))
            name = path + plen;
    }

    fprintf(ctx->cuefile, "FILE \"%s\" %s\n", name,
            t->track_is_data ? "BINARY" : "WAVE");

    if (!write_appended_pregap && !after_htoa)
        fprintf(ctx->cuefile, "  TRACK %02d %s\n", tm->number,
                !t->track_is_data ? "AUDIO" :
                t->data_mode == 2 ? "MODE2/2352" : "MODE1/2352");

    if (!t->track_is_data && !write_appended_pregap && !after_htoa) {
        CLOG("    TITLE \"%s\"\n", tm->meta, "title");
        CLOG("    PERFORMER \"%s\"\n", tm->meta, "artist");
        if (tm->disc_isrc) {
            fprintf(ctx->cuefile, "    ISRC %s\n", tm->disc_isrc);
        }
    }

    if (t->dropped_pregap_start != CDIO_INVALID_LSN) {
        cyanrip_frames_to_cue(t->start_lsn_sig - t->dropped_pregap_start, time_00);
        cyanrip_frames_to_cue(0, time_01);
    } else if (t->merged_pregap_end != CDIO_INVALID_LSN) {
        cyanrip_frames_to_cue(0, time_00);
        cyanrip_frames_to_cue(t->merged_pregap_end - t->start_lsn_sig, time_01);
    } else {
        cyanrip_frames_to_cue(0, time_01);
    }

    if (!after_htoa && tm->preemphasis && !ctx->settings.deemphasis &&
        !ctx->settings.force_deemphasis)
        fprintf(ctx->cuefile, "    FLAGS PRE\n");

    if (htoa) {
        fprintf(ctx->cuefile, "    INDEX 00 %s\n", time_01);
    } else if (t->dropped_pregap_start != CDIO_INVALID_LSN &&
        t->dropped_pregap_start != t->start_lsn) {
        fprintf(ctx->cuefile, "    PREGAP %s\n",   time_00);
        fprintf(ctx->cuefile, "    INDEX 01 %s\n", time_01);
    } else if (t->merged_pregap_end != CDIO_INVALID_LSN) {
        fprintf(ctx->cuefile, "    INDEX 00 %s\n", time_00);
        fprintf(ctx->cuefile, "    INDEX 01 %s\n", time_01);
    } else {
        fprintf(ctx->cuefile, "    INDEX 01 %s\n", time_01);
    }

    fflush(ctx->cuefile);
}

void ad_cue_end(ad_ctx *ctx)
{
    if (!ctx->cuefile)
        return;

    fclose(ctx->cuefile);
    ctx->cuefile = NULL;
}
